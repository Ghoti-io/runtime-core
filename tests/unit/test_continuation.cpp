/**
 * @file
 *
 * The continuation record (a/continuation.h, RC-1): its layout, its fixed
 * position, the deliver-once and resume protocol, chains, and that every
 * consumer of the guest stack (roots, unwind, walks, snapshots) reads it by
 * core's layout rather than the engine's descriptor.
 */

#include "test_helpers.h"

#include "../../src/a/guest_internal.h"
#include "../../src/b/context_internal.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <thread>
#include <vector>

namespace {

GRCORE_FrameRef push_ok(GRCORE_Stack * s, GRCORE_EngineId e, size_t slots) {
  GRCORE_FrameRef f = {0};
  EXPECT_EQ(grcore_stack_push(s, e, slots, &f), GRCORE_OK);
  return f;
}

struct Snap {
  GRCORE_Snapshot * s = nullptr;
  ~Snap() { grcore_snapshot_release(s); }
};

GRCORE_CallbackPosition position_of(GRCORE_Stack * s, GRCORE_FrameRef f) {
  GRCORE_CallbackPosition p = {99, 99, 99, 99};
  EXPECT_EQ(grcore_stack_callback_position(s, f, &p), GRCORE_OK);
  return p;
}

GRCORE_PollIdentity identity_of(GRCORE_Stack * s, GRCORE_FrameRef f) {
  GRCORE_PollIdentity id = {};
  EXPECT_EQ(grcore_stack_identity(s, f, &id), GRCORE_OK);
  return id;
}

constexpr uint64_t kCallback = 0x5EC0DE0000000011ull;
constexpr uint64_t kSavedA = 0xA11CE00000000001ull;
constexpr uint64_t kSavedB = 0xA11CE00000000002ull;

/* An alpha frame at (7, 3) inside step 2 of a callback, which returned
 * PENDING: the record above it holds two saved values. */
struct Pending {
  StackWorld w;
  GRCORE_FrameRef frame = {0};
  GRCORE_FrameRef record = {0};
  Pending() {
    frame = push_ok(w.stack, w.alpha, 2);
    EXPECT_EQ(grcore_stack_poll(w.ctx, 7, 3), GRCORE_VERDICT_CONTINUE);
    EXPECT_EQ(grcore_stack_callback_begin(w.stack, frame, 2), GRCORE_OK);
    const uint64_t values[] = {kSavedA, kSavedB};
    EXPECT_EQ(grcore_continuation_push(
                  w.stack, w.alpha, kCallback, 5, 2, values, 2, &record),
        GRCORE_OK);
  }
};

} // namespace

TEST(Continuation, APushedRecordReadsBackAndTakesTheContinuedPosition) {
  Pending p;
  EXPECT_EQ(grcore_stack_frame_count(p.w.stack), 2u);
  EXPECT_EQ(grcore_stack_top(p.w.stack).offset, p.record.offset);
  GRCORE_FrameKind kind = GRCORE_FRAME_GUEST;
  ASSERT_EQ(grcore_stack_frame_kind(p.w.stack, p.record, &kind), GRCORE_OK);
  EXPECT_EQ(kind, GRCORE_FRAME_BOUNDARY);
  ASSERT_EQ(grcore_stack_frame_kind(p.w.stack, p.frame, &kind), GRCORE_OK);
  EXPECT_EQ(kind, GRCORE_FRAME_GUEST);
  GRCORE_Continuation c;
  ASSERT_EQ(grcore_continuation_read(p.w.stack, p.record, &c), GRCORE_OK);
  EXPECT_EQ(c.engine, p.w.alpha);
  EXPECT_EQ(c.callback, kCallback);
  EXPECT_EQ(c.continuation, 5u);
  EXPECT_EQ(c.step, 2u);
  EXPECT_EQ(c.status, GRCORE_CALLEE_RUNNING);
  EXPECT_EQ(c.delivered, 0u);
  EXPECT_EQ(c.value_count, 2u);
  uint64_t v = 0;
  ASSERT_EQ(grcore_continuation_value(p.w.stack, p.record, 0, &v), GRCORE_OK);
  EXPECT_EQ(v, kSavedA);
  ASSERT_EQ(grcore_continuation_value(p.w.stack, p.record, 1, &v), GRCORE_OK);
  EXPECT_EQ(v, kSavedB);
  EXPECT_EQ(grcore_continuation_value(p.w.stack, p.record, 2, &v), GRCORE_ERR_INVALID);
  // The record is where the continued operation waits: its identity, and the
  // callback's step with no poll made yet.
  GRCORE_PollIdentity id = identity_of(p.w.stack, p.record);
  EXPECT_EQ(id.function, 7u);
  EXPECT_EQ(id.offset, 3u);
  EXPECT_EQ(id.engine, p.w.alpha);
  GRCORE_CallbackPosition pos = position_of(p.w.stack, p.record);
  EXPECT_EQ(pos.step, 2u);
  EXPECT_EQ(pos.poll_index, 0u);
  EXPECT_EQ(pos.in_callback, 1u);
  EXPECT_EQ(pos.continuation, 6u) << "waits to run continuation 5";
  // The frame it continues is still in the callback's own body.
  EXPECT_EQ(position_of(p.w.stack, p.frame).continuation, 0u);
  // The fixed slots are laid out as agreed (AD-17): read them raw.
  uint64_t raw[GRCORE_CONTINUATION_FIXED_SLOTS + 2];
  for (size_t i = 0; i < GRCORE_CONTINUATION_FIXED_SLOTS + 2; i++) {
    ASSERT_EQ(grcore_stack_slot_get(p.w.stack, p.record, i, &raw[i]), GRCORE_OK);
  }
  const uint64_t want[] = {GRCORE_CONTINUATION_VERSION, kCallback, 5, 2,
      GRCORE_CALLEE_RUNNING, 2, 0, kSavedA, kSavedB};
  for (size_t i = 0; i < GRCORE_CONTINUATION_FIXED_SLOTS + 2; i++) {
    EXPECT_EQ(raw[i], want[i]) << "slot " << i;
  }
  // A record with no saved values.
  GRCORE_FrameRef r2;
  ASSERT_EQ(grcore_continuation_push(p.w.stack, p.w.alpha, 1, 0, 0, nullptr, 0, &r2),
      GRCORE_OK);
  ASSERT_EQ(grcore_continuation_read(p.w.stack, r2, &c), GRCORE_OK);
  EXPECT_EQ(c.value_count, 0u);
  EXPECT_EQ(grcore_continuation_value(p.w.stack, r2, 0, &v), GRCORE_ERR_INVALID);
}

TEST(Continuation, ARefusedPushPushesNothing) {
  StackWorld w;
  GRCORE_FrameRef r = {12345};
  const uint64_t values[] = {1};
  // No frame to continue.
  EXPECT_EQ(grcore_continuation_push(w.stack, w.alpha, 1, 0, 0, values, 1, &r),
      GRCORE_ERR_INVALID);
  GRCORE_FrameRef f = push_ok(w.stack, w.alpha, 1);
  // The top frame is another engine's.
  EXPECT_EQ(grcore_continuation_push(w.stack, w.beta, 1, 0, 0, values, 1, &r),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_push(w.stack, w.alpha, 1, 0, 0, nullptr, 1, &r),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_push(w.stack, w.alpha, 1, 0, 0, values, 1, nullptr),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_push(nullptr, w.alpha, 1, 0, 0, values, 1, &r),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_push(
                w.stack, w.alpha, 1, 0, 0, values, SIZE_MAX, &r),
      GRCORE_ERR_INVALID);
  // A continuation index a callback position cannot carry as c + 1.
  EXPECT_EQ(grcore_continuation_push(
                w.stack, w.alpha, 1, UINT32_MAX, 0, values, 1, &r),
      GRCORE_ERR_INVALID);
  // A non-owner.
  GRCORE_Result other = GRCORE_OK;
  std::thread t([&] {
    other = grcore_continuation_push(w.stack, w.alpha, 1, 0, 0, values, 1, &r);
  });
  t.join();
  EXPECT_EQ(other, GRCORE_ERR_INVALID);
  EXPECT_EQ(r.offset, 12345u) << "written only on success";
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 1u);
  EXPECT_EQ(grcore_stack_top(w.stack).offset, f.offset);
  // The guest frame is not a record.
  GRCORE_Continuation c;
  EXPECT_EQ(grcore_continuation_read(w.stack, f, &c), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_deliver(w.stack, f, GRCORE_CALLEE_RETURNED, 1),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_resume(w.stack, f, nullptr), GRCORE_ERR_INVALID);
}

TEST(Continuation, APushBeyondTheDepthBudgetIsALimit) {
  StackWorld w(GRCORE_UNLIMITED, GRCORE_UNLIMITED, GRCORE_DEFAULT_MEMORY_RESERVE, 1);
  push_ok(w.stack, w.alpha, 1);
  GRCORE_FrameRef r;
  EXPECT_EQ(grcore_continuation_push(w.stack, w.alpha, 1, 0, 0, nullptr, 0, &r),
      GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 1u);
}

TEST(Continuation, ARecordsSlotsAndPositionAreCoresAlone) {
  Pending p;
  EXPECT_EQ(grcore_stack_slot_set(p.w.stack, p.record, 7, 1), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_stack_slots(p.w.stack, p.record), nullptr);
  GRCORE_PollIdentity elsewhere = {9, 9, p.w.alpha};
  EXPECT_EQ(grcore_stack_set_identity(p.w.stack, p.record, elsewhere),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_stack_set_poll_position(p.w.stack, p.record, elsewhere),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_stack_callback_begin(p.w.stack, p.record, 9), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_stack_callback_end(p.w.stack, p.record), GRCORE_ERR_INVALID);
  // Nor does a poll a callee makes through its call object.
  ASSERT_EQ(grcore_runtime_poll(p.w.ctx, 1, GRCORE_HERE), GRCORE_OK);
  ASSERT_EQ(grcore_runtime_poll(p.w.ctx, 1, GRCORE_HERE), GRCORE_OK);
  {
    GRCORE_CallbackPosition fixed = position_of(p.w.stack, p.record);
    EXPECT_EQ(fixed.step, 2u);
    EXPECT_EQ(fixed.poll_index, 0u);
    EXPECT_EQ(fixed.in_callback, 1u);
    EXPECT_EQ(fixed.continuation, 6u);
  }
  // A poll with the record on top (a callee with no guest frame is running)
  // does not move it.
  EXPECT_EQ(grcore_stack_poll(p.w.ctx, 9, 9), GRCORE_VERDICT_CONTINUE);
  GRCORE_PollIdentity id = identity_of(p.w.stack, p.record);
  EXPECT_EQ(id.function, 7u);
  EXPECT_EQ(id.offset, 3u);
  EXPECT_EQ(position_of(p.w.stack, p.record).step, 2u);
  uint64_t v = 0;
  ASSERT_EQ(grcore_continuation_value(p.w.stack, p.record, 0, &v), GRCORE_OK);
  EXPECT_EQ(v, kSavedA);
  // The guest frame under it is still the engine's to write.
  EXPECT_EQ(grcore_stack_slot_set(p.w.stack, p.frame, 0, 1), GRCORE_OK);
  EXPECT_NE(grcore_stack_slots(p.w.stack, p.frame), nullptr);
}

TEST(Continuation, ADeliveryIsMadeOnceAtTheTopAndResumeRestartsTheStep) {
  Pending p;
  // The callee runs in a guest frame above the record, and polls through its
  // call object: the counts are the callee's, not the waiting frame's.
  GRCORE_FrameRef callee = push_ok(p.w.stack, p.w.alpha, 1);
  EXPECT_EQ(grcore_continuation_deliver(p.w.stack, p.record, GRCORE_CALLEE_RETURNED, 1),
      GRCORE_ERR_INVALID) << "the callee's frame is still above it";
  EXPECT_EQ(grcore_continuation_resume(p.w.stack, p.record, nullptr), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_stack_pop(p.w.stack), GRCORE_OK);
  (void)callee;
  EXPECT_EQ(grcore_continuation_resume(p.w.stack, p.record, nullptr),
      GRCORE_ERR_INVALID) << "nothing delivered yet";
  EXPECT_EQ(grcore_continuation_deliver(p.w.stack, p.record, GRCORE_CALLEE_RUNNING, 1),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_deliver(
                p.w.stack, p.record, static_cast<GRCORE_CalleeStatus>(3), 1),
      GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_continuation_deliver(p.w.stack, p.record, GRCORE_CALLEE_RAISED, 0x77),
      GRCORE_OK);
  EXPECT_EQ(grcore_continuation_deliver(p.w.stack, p.record, GRCORE_CALLEE_RETURNED, 0x88),
      GRCORE_ERR_INVALID) << "delivered once";
  GRCORE_Continuation c;
  ASSERT_EQ(grcore_continuation_read(p.w.stack, p.record, &c), GRCORE_OK);
  EXPECT_EQ(c.status, GRCORE_CALLEE_RAISED);
  EXPECT_EQ(c.delivered, 0x77u);
  // The waiting frame had polled inside its callback before PENDING.
  ASSERT_EQ(grcore_stack_callback_end(p.w.stack, p.frame), GRCORE_OK);
  GRCORE_FrameRef below = {0};
  ASSERT_EQ(grcore_continuation_resume(p.w.stack, p.record, &below), GRCORE_OK);
  EXPECT_EQ(below.offset, p.frame.offset);
  EXPECT_EQ(grcore_stack_frame_count(p.w.stack), 1u);
  EXPECT_FALSE(grcore_stack_frame_valid(p.w.stack, p.record));
  // The continuation resumes the record's step, from poll 0, in continuation
  // 5: its poll 1 is not the callback body's poll 1.
  GRCORE_CallbackPosition pos = position_of(p.w.stack, p.frame);
  EXPECT_EQ(pos.step, 2u);
  EXPECT_EQ(pos.poll_index, 0u);
  EXPECT_EQ(pos.in_callback, 1u);
  EXPECT_EQ(pos.continuation, 6u);
  ASSERT_EQ(grcore_runtime_poll(p.w.ctx, 1, GRCORE_HERE), GRCORE_OK);
  ASSERT_EQ(grcore_runtime_poll(p.w.ctx, 1, GRCORE_HERE), GRCORE_OK);
  pos = position_of(p.w.stack, p.frame);
  EXPECT_EQ(pos.poll_index, 1u);
  EXPECT_EQ(pos.continuation, 6u);
  // A callback begun afresh is in its own body again.
  ASSERT_EQ(grcore_stack_callback_begin(p.w.stack, p.frame, 2), GRCORE_OK);
  EXPECT_EQ(position_of(p.w.stack, p.frame).continuation, 0u);
  // Leaving the operation leaves the continuation with it.
  ASSERT_EQ(grcore_continuation_push(p.w.stack, p.w.alpha, kCallback, 0, 2,
                nullptr, 0, &p.record),
      GRCORE_OK);
  ASSERT_EQ(grcore_continuation_deliver(p.w.stack, p.record, GRCORE_CALLEE_RETURNED, 1),
      GRCORE_OK);
  ASSERT_EQ(grcore_continuation_resume(p.w.stack, p.record, nullptr), GRCORE_OK);
  EXPECT_EQ(position_of(p.w.stack, p.frame).continuation, 1u) << "continuation 0";
  EXPECT_EQ(grcore_stack_poll(p.w.ctx, 7, 4), GRCORE_VERDICT_CONTINUE);
  pos = position_of(p.w.stack, p.frame);
  EXPECT_EQ(pos.in_callback, 0u);
  EXPECT_EQ(pos.continuation, 0u);
  // As does ending the callback.
  ASSERT_EQ(grcore_stack_callback_begin(p.w.stack, p.frame, 1), GRCORE_OK);
  ASSERT_EQ(grcore_continuation_push(p.w.stack, p.w.alpha, kCallback, 3, 1,
                nullptr, 0, &p.record),
      GRCORE_OK);
  ASSERT_EQ(grcore_continuation_deliver(p.w.stack, p.record, GRCORE_CALLEE_RETURNED, 1),
      GRCORE_OK);
  ASSERT_EQ(grcore_continuation_resume(p.w.stack, p.record, nullptr), GRCORE_OK);
  EXPECT_EQ(position_of(p.w.stack, p.frame).continuation, 4u);
  ASSERT_EQ(grcore_stack_callback_end(p.w.stack, p.frame), GRCORE_OK);
  EXPECT_EQ(position_of(p.w.stack, p.frame).continuation, 0u);
}

TEST(Continuation, FinishDeliversReadsAndResumesInOneCall) {
  Pending p;
  GRCORE_Continuation c = {};
  uint64_t values[2] = {0, 0};
  GRCORE_FrameRef below = {0};
  EXPECT_EQ(grcore_stack_guest_frame(p.w.stack).offset, p.frame.offset);
  EXPECT_EQ(grcore_continuation_finish(p.w.stack, GRCORE_CALLEE_RUNNING, 1, &c, values, 2, &below),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_finish(p.w.stack, GRCORE_CALLEE_RETURNED, 1, nullptr, values, 2, &below),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_finish(p.w.stack, GRCORE_CALLEE_RETURNED, 1, &c, nullptr, 2, &below),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_stack_frame_count(p.w.stack), 2u) << "a refusal changes nothing";
  // A capacity below the count takes the first words and no more.
  ASSERT_EQ(grcore_continuation_finish(p.w.stack, GRCORE_CALLEE_RAISED, 0x77, &c, values, 1, &below),
      GRCORE_OK);
  EXPECT_EQ(c.engine, p.w.alpha);
  EXPECT_EQ(c.callback, kCallback);
  EXPECT_EQ(c.continuation, 5u);
  EXPECT_EQ(c.step, 2u);
  EXPECT_EQ(c.status, GRCORE_CALLEE_RAISED);
  EXPECT_EQ(c.delivered, 0x77u);
  EXPECT_EQ(c.value_count, 2u);
  EXPECT_EQ(values[0], kSavedA);
  EXPECT_EQ(values[1], 0u);
  EXPECT_EQ(below.offset, p.frame.offset);
  EXPECT_EQ(grcore_stack_frame_count(p.w.stack), 1u);
  GRCORE_CallbackPosition pos = position_of(p.w.stack, p.frame);
  EXPECT_EQ(pos.step, 2u);
  EXPECT_EQ(pos.continuation, 6u);
  // A frame that is no record is refused.
  EXPECT_EQ(grcore_continuation_finish(p.w.stack, GRCORE_CALLEE_RETURNED, 1, &c, values, 2, nullptr),
      GRCORE_ERR_INVALID);
}

TEST(Continuation, TheGuestFrameIsTheOneUnderTheRecords) {
  Pending p;
  GRCORE_FrameRef inner;
  ASSERT_EQ(grcore_continuation_push(p.w.stack, p.w.alpha, 9, 1, 4, nullptr, 0, &inner),
      GRCORE_OK);
  EXPECT_EQ(grcore_stack_guest_frame(p.w.stack).offset, p.frame.offset);
  GRCORE_FrameRef callee = push_ok(p.w.stack, p.w.alpha, 1);
  EXPECT_EQ(grcore_stack_guest_frame(p.w.stack).offset, callee.offset);
  EXPECT_EQ(grcore_stack_guest_frame(nullptr).offset, 0u);
}

TEST(Continuation, RecordsOfAChainStackAndEachResumesItsOwnStep) {
  Pending p;
  // The callee is a native with no guest frame: it is called with the record
  // on top, and returns PENDING at its own step 4.
  GRCORE_FrameRef inner;
  const uint64_t values[] = {kSavedB};
  ASSERT_EQ(grcore_continuation_push(p.w.stack, p.w.alpha, 9, 1, 4, values, 1, &inner),
      GRCORE_OK);
  EXPECT_EQ(grcore_stack_frame_count(p.w.stack), 3u);
  GRCORE_PollIdentity id = identity_of(p.w.stack, inner);
  EXPECT_EQ(id.function, 7u);
  EXPECT_EQ(id.offset, 3u);
  EXPECT_EQ(position_of(p.w.stack, inner).step, 4u);
  EXPECT_EQ(position_of(p.w.stack, inner).continuation, 2u);
  // The outer record is not deliverable while the inner one is above it.
  EXPECT_EQ(grcore_continuation_deliver(p.w.stack, p.record, GRCORE_CALLEE_RETURNED, 1),
      GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_continuation_deliver(p.w.stack, inner, GRCORE_CALLEE_RETURNED, 0x10),
      GRCORE_OK);
  GRCORE_FrameRef below = {0};
  ASSERT_EQ(grcore_continuation_resume(p.w.stack, inner, &below), GRCORE_OK);
  EXPECT_EQ(below.offset, p.record.offset);
  // The record below keeps its own step (2) and continuation (5), not the
  // inner one's (4, 1).
  GRCORE_CallbackPosition pos = position_of(p.w.stack, p.record);
  EXPECT_EQ(pos.step, 2u);
  EXPECT_EQ(pos.poll_index, 0u);
  EXPECT_EQ(pos.continuation, 6u);
  // Its continuation delivers the native's result to the outer record.
  ASSERT_EQ(grcore_continuation_deliver(p.w.stack, p.record, GRCORE_CALLEE_RETURNED, 0x20),
      GRCORE_OK);
  ASSERT_EQ(grcore_continuation_resume(p.w.stack, p.record, &below), GRCORE_OK);
  EXPECT_EQ(below.offset, p.frame.offset);
  EXPECT_EQ(position_of(p.w.stack, p.frame).step, 2u);
  EXPECT_EQ(position_of(p.w.stack, p.frame).continuation, 6u);
}

TEST(Continuation, RootsAreTheDeliveredAndSavedValuesByCoresLayout) {
  Pending p;
  // Alpha's descriptor calls odd slots VALUE; a record's are 6 and up.
  ASSERT_EQ(grcore_stack_pop(p.w.stack), GRCORE_OK);
  const uint64_t values[] = {kSavedA, kSavedB, 0xCC};
  GRCORE_FrameRef r;
  ASSERT_EQ(grcore_continuation_push(p.w.stack, p.w.alpha, kCallback, 3, 1, values, 3, &r),
      GRCORE_OK);
  ASSERT_EQ(grcore_continuation_deliver(p.w.stack, r, GRCORE_CALLEE_RETURNED, 0xDD),
      GRCORE_OK);
  struct Seen {
    std::vector<uint64_t> values;
  } seen;
  GRCORE_RootVisitor v = {};
  v.user = &seen;
  v.slot = [](void * user, uint64_t * slot) {
    static_cast<Seen *>(user)->values.push_back(*slot);
    *slot += 1; // a moving collector updates the record in place
  };
  ASSERT_EQ(grcore_stack_slot_set(p.w.stack, p.frame, 1, 0xF1), GRCORE_OK);
  ASSERT_EQ(grcore_context_enumerate_roots(p.w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(seen.values, (std::vector<uint64_t>{0xDD, kSavedA, kSavedB, 0xCC, 0xF1}));
  GRCORE_Continuation c;
  ASSERT_EQ(grcore_continuation_read(p.w.stack, r, &c), GRCORE_OK);
  EXPECT_EQ(c.delivered, 0xDEu);
  EXPECT_EQ(c.callback, kCallback) << "a RAW slot is never visited";
  uint64_t w = 0;
  ASSERT_EQ(grcore_continuation_value(p.w.stack, r, 2, &w), GRCORE_OK);
  EXPECT_EQ(w, 0xCDu);
}

TEST(Continuation, TheEnginesHooksAreNeverCalledForARecord) {
  HookWorld w;
  GRCORE_FrameRef f = push_ok(w.stack, w.delta, 1);
  ASSERT_EQ(grcore_stack_slot_set(w.stack, f, 0, 0xD1), GRCORE_OK);
  GRCORE_FrameRef r;
  ASSERT_EQ(grcore_continuation_push(w.stack, w.delta, 1, 0, 0, nullptr, 0, &r),
      GRCORE_OK);
  GRCORE_FrameRef callee = push_ok(w.stack, w.delta, 1);
  ASSERT_EQ(grcore_stack_slot_set(w.stack, callee, 0, 0xD2), GRCORE_OK);
  GRCORE_RootVisitor v = {};
  v.slot = [](void *, uint64_t *) {};
  ASSERT_EQ(grcore_context_enumerate_roots(w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(w.log.root_functions.size(), 2u) << "roots ran for the two guest frames only";
  // A limit unwind pops the record with the frames and runs no hook for it.
  size_t popped = 0;
  ASSERT_EQ(grcore_unwind_all(w.stack, &popped), GRCORE_OK);
  EXPECT_EQ(popped, 3u);
  EXPECT_EQ(w.log.unwound, (std::vector<uint64_t>{0xD2, 0xD1}));
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 0u);
  EXPECT_EQ(grcore_context_depth(w.ctx, GRCORE_DEPTH_GUEST), 0u);
}

TEST(Continuation, AWalkShowsTheRecordWithCoresSlotKindsAndNoScopes) {
  Pending p;
  // A walk needs a paused context: pause it with the record on top (the poll
  // leaves the record where it is).
  ASSERT_EQ(grcore_context_set_fuel(p.w.ctx, 0), GRCORE_OK);
  Fn pause{[&](GRCORE_Context * c) {
    grcore_context_charge_fuel(c, 1);
    EXPECT_EQ(grcore_stack_poll(c, 9, 9), GRCORE_VERDICT_PAUSE);
    return GRCORE_STEP_PAUSED;
  }};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(p.w.ctx, fn_entry, &pause, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  GRCORE_FrameWalk walk;
  ASSERT_EQ(grcore_frame_walk_begin(p.w.ctx, &walk), GRCORE_OK);
  GRCORE_AbstractFrame f;
  ASSERT_TRUE(grcore_frame_walk_next(&walk, &f));
  EXPECT_EQ(f.frame.offset, p.record.offset);
  EXPECT_EQ(f.identity.function, 7u);
  EXPECT_EQ(f.identity.offset, 3u);
  EXPECT_EQ(grcore_frame_scope_count(&f), 0u);
  GRCORE_SlotKind kind;
  uint64_t value;
  ASSERT_EQ(grcore_frame_slot(&f, 1, &kind, &value), GRCORE_OK);
  EXPECT_EQ(kind, GRCORE_SLOT_RAW) << "alpha's descriptor would call slot 1 VALUE";
  EXPECT_EQ(value, kCallback);
  ASSERT_EQ(grcore_frame_slot(&f, 6, &kind, &value), GRCORE_OK);
  EXPECT_EQ(kind, GRCORE_SLOT_VALUE) << "alpha's descriptor would call slot 6 RAW";
  ASSERT_EQ(grcore_frame_slot(&f, 8, &kind, &value), GRCORE_OK);
  EXPECT_EQ(kind, GRCORE_SLOT_VALUE);
  EXPECT_EQ(value, kSavedB);
  ASSERT_TRUE(grcore_frame_walk_next(&walk, &f));
  EXPECT_EQ(f.frame.offset, p.frame.offset);
  EXPECT_EQ(grcore_frame_scope_count(&f), 2u);
  EXPECT_FALSE(grcore_frame_walk_next(&walk, &f));
}

TEST(Continuation, ARecordRoundTripsThroughASnapshotWithItsValuesSettledLater) {
  Pending src;
  ASSERT_EQ(grcore_continuation_deliver(src.w.stack, src.record, GRCORE_CALLEE_RETURNED,
                kSavedA + 7),
      GRCORE_OK);
  Snap snap;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &snap.s), GRCORE_OK);
  const void * blob = nullptr;
  size_t size = 0;
  ASSERT_EQ(grcore_snapshot_blob(snap.s, "runtime-core.guest", &blob, &size), GRCORE_OK);
  const auto * bytes = static_cast<const unsigned char *>(blob);
  // A snapshot is little-endian on every host.
  auto has = [&](uint64_t w) {
    for (size_t i = 0; i + 8 <= size; i++) {
      uint64_t x = 0;
      for (size_t k = 0; k < 8; k++) {
        x |= static_cast<uint64_t>(bytes[i + k]) << (8 * k);
      }
      if (x == w) return true;
    }
    return false;
  };
  EXPECT_TRUE(has(kCallback));
  EXPECT_FALSE(has(kSavedA)) << "a saved value is a reference";
  EXPECT_FALSE(has(kSavedB));
  EXPECT_FALSE(has(kSavedA + 7)) << "the delivered value is a reference";
  StackWorld dst;
  ASSERT_EQ(grcore_context_restore(dst.ctx, snap.s, nullptr), GRCORE_OK);
  GRCORE_FrameRef r = grcore_stack_top(dst.stack);
  EXPECT_EQ(r.offset, src.record.offset);
  GRCORE_Continuation c;
  ASSERT_EQ(grcore_continuation_read(dst.stack, r, &c), GRCORE_OK);
  EXPECT_EQ(c.callback, kCallback);
  EXPECT_EQ(c.continuation, 5u);
  EXPECT_EQ(c.step, 2u);
  EXPECT_EQ(c.status, GRCORE_CALLEE_RETURNED);
  EXPECT_EQ(c.delivered, 0u);
  EXPECT_EQ(c.value_count, 2u);
  EXPECT_EQ(position_of(dst.stack, r).step, 2u);
  // The restored record works: resume it.
  GRCORE_FrameRef below;
  ASSERT_EQ(grcore_continuation_resume(dst.stack, r, &below), GRCORE_OK);
  EXPECT_EQ(below.offset, src.frame.offset);
}

TEST(Continuation, ASnapshotWhoseRecordIsMalformedIsCorrupt) {
  Pending src;
  Snap snap;
  ASSERT_EQ(grcore_context_snapshot(src.w.ctx, nullptr, &snap.s), GRCORE_OK);
  const void * data = nullptr;
  size_t size = 0;
  ASSERT_EQ(grcore_snapshot_blob(snap.s, "runtime-core.guest", &data, &size), GRCORE_OK);
  std::vector<unsigned char> good(static_cast<const unsigned char *>(data),
      static_cast<const unsigned char *>(data) + size);
  // The record's slot 1 is the callback id; find it, and the header a header's
  // size before slot 0, and the continued frame's (two slots) before that.
  size_t at = SIZE_MAX;
  for (size_t i = 0; i + 8 <= good.size(); i++) {
    uint64_t w;
    w = get_le(good.data() + i, 8);
    if (w == kCallback) {
      at = i;
      break;
    }
  }
  ASSERT_NE(at, SIZE_MAX);
  const size_t slot0 = at - 8;
  const size_t header = slot0 - GRCORE_FRAME_HEADER;
  const size_t below = header - (GRCORE_FRAME_HEADER + 16);
  auto half = [&](std::vector<unsigned char> & b, size_t off, uint32_t w) {
    put_le(b.data() + off, w, 4);
  };
  auto word = [&](std::vector<unsigned char> & b, size_t off, uint64_t w) {
    put_le(b.data() + off, w, 8);
  };
  struct Fake {
    static GRCORE_Result snapshot(GRCORE_Context *, void * value,
        GRCORE_SnapshotWriter * writer) {
      const auto & bytes = *static_cast<std::vector<unsigned char> *>(value);
      return grcore_snapshot_writer_write(writer, bytes.data(), bytes.size());
    }
    static GRCORE_Result restore(GRCORE_Context *, void *, GRCORE_SnapshotReader *,
        void *, GRCORE_RestoreMode) { return GRCORE_OK; }
    static GRCORE_Result settle(GRCORE_Context *, void *, void *,
        GRCORE_SettleMode) { return GRCORE_OK; }
  };
  static const GRCORE_Key fake = GRCORE_KEY_INIT("runtime-core.guest",
      GRCORE_CARDINALITY_ONE, GRCORE_PHASE_NONE, nullptr, nullptr,
      Fake::snapshot, Fake::restore, Fake::settle, grcore_build_identity());
  auto restore = [&](std::vector<unsigned char> bytes) {
    RunWorld source;
    EXPECT_EQ(grcore_context_register(source.ctx, &fake, &bytes), GRCORE_OK);
    Snap s;
    EXPECT_EQ(grcore_context_snapshot(source.ctx, nullptr, &s.s), GRCORE_OK);
    StackWorld dst;
    GRCORE_Result r = grcore_context_restore(dst.ctx, s.s, nullptr);
    if (r != GRCORE_OK) {
      EXPECT_EQ(grcore_stack_frame_count(dst.stack), 0u) << "a refused restore";
    }
    return r;
  };
  // The control: the blob as written restores.
  EXPECT_EQ(restore(good), GRCORE_OK);
  {
    auto b = good;
    word(b, slot0, GRCORE_CONTINUATION_VERSION + 1);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "another record version";
  }
  {
    auto b = good;
    word(b, slot0 + 8 * 4, 3);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a status past RAISED";
  }
  {
    auto b = good;
    word(b, slot0 + 8 * 5, 3);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a count the frame does not hold";
  }
  {
    auto b = good;
    word(b, slot0 + 8 * 3, UINT64_C(1) << 32);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a step past 32 bits";
  }
  {
    auto b = good;
    uint32_t kind = 2;
    // The wire header is the struct's fields in order with no padding.
    put_le(b.data() + header + offsetof(GRCORE_FrameHeader, kind), kind, 4);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a frame kind nobody knows";
  }
  // The header's position must be the one the slots name.
  {
    auto b = good;
    half(b, header + offsetof(GRCORE_FrameHeader, step), 3);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a header step not the record's";
  }
  {
    auto b = good;
    half(b, header + offsetof(GRCORE_FrameHeader, continuation), 5);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a continuation not the record's + 1";
  }
  {
    auto b = good;
    word(b, slot0 + 8 * 2, UINT32_MAX);
    half(b, header + offsetof(GRCORE_FrameHeader, continuation), 0);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "an index whose + 1 wraps";
  }
  {
    auto b = good;
    half(b, header + offsetof(GRCORE_FrameHeader, in_callback), 0);
    half(b, header + offsetof(GRCORE_FrameHeader, step), 0);
    half(b, header + offsetof(GRCORE_FrameHeader, continuation), 0);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a record outside its callback";
  }
  {
    auto b = good;
    half(b, header + offsetof(GRCORE_FrameHeader, callback_polls), 1);
    half(b, header + offsetof(GRCORE_FrameHeader, callback_poll), 1);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a record that has polled";
  }
  {
    auto b = good;
    half(b, header + offsetof(GRCORE_FrameHeader, callback_polls), 1);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a record that counts a poll";
  }
  {
    auto b = good;
    half(b, header + offsetof(GRCORE_FrameHeader, reserved), 1);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "the reserved word set";
  }
  // A frame outside a callback has no continuation. The control: the
  // continued frame taken out of its callback, with nothing else, restores.
  for (uint32_t continuation : {0u, 1u}) {
    auto b = good;
    half(b, below + offsetof(GRCORE_FrameHeader, in_callback), 0);
    half(b, below + offsetof(GRCORE_FrameHeader, step), 0);
    half(b, below + offsetof(GRCORE_FrameHeader, continuation), continuation);
    EXPECT_EQ(restore(b), continuation == 0 ? GRCORE_OK : GRCORE_ERR_CORRUPT)
        << continuation;
  }
}

namespace {

/* A second engine, test-only, that drives the whole protocol on alpha frames
 * with no lang-tang code. Function 7's operation at offset 3 calls a host
 * callback (step 2) that calls guest function 9 and returns PENDING; 9 loops
 * `n` times, charging one unit of fuel and polling each time; its result
 * goes to continuation 0, which reads the saved value and the result and
 * finishes. Every position lives on the guest stack, so a pause returns
 * through no C frame and the entry picks up from the stack alone, on whatever
 * thread resumes it. The counters are what the protocol promises: the
 * callback's body and its continuation each run once per operation, however
 * often the run pauses.
 */
struct Tiny {
  GRCORE_EngineId engine = 0;
  uint64_t n = 5;
  int body_runs = 0;
  int continuation_runs = 0;
  uint64_t seen_saved = 0;
  uint64_t seen_result = 0;
  GRCORE_CallbackPosition in_continuation = {};
  size_t max_activations = 0; // C-side activation records seen at a poll
  GRCORE_FrameRef record = {0};
};

GRCORE_Step tiny_unwound(GRCORE_Stack * s) {
  size_t popped = 0;
  EXPECT_EQ(grcore_unwind_all(s, &popped), GRCORE_OK);
  return GRCORE_STEP_UNWOUND;
}

GRCORE_Step tiny_entry(GRCORE_Context * c, void * state) {
  auto * t = static_cast<Tiny *>(state);
  GRCORE_Stack * s = grcore_context_stack(c);
  if (grcore_stack_frame_count(s) == 0) {
    // The caller's operation: frame 7 at offset 3, inside step 2.
    GRCORE_FrameRef f;
    EXPECT_EQ(grcore_stack_push(s, t->engine, 2, &f), GRCORE_OK);
    EXPECT_EQ(grcore_stack_poll(c, 7, 3), GRCORE_VERDICT_CONTINUE);
    EXPECT_EQ(grcore_stack_callback_begin(s, f, 2), GRCORE_OK);
    // The callback's body: it calls function 9 and returns PENDING.
    t->body_runs++;
    const uint64_t saved[] = {kSavedA};
    EXPECT_EQ(grcore_continuation_push(
                  s, t->engine, kCallback, 0, 2, saved, 1, &t->record),
        GRCORE_OK);
    GRCORE_FrameRef callee;
    EXPECT_EQ(grcore_stack_push(s, t->engine, 2, &callee), GRCORE_OK);
  }
  for (;;) {
    GRCORE_FrameRef top = grcore_stack_top(s);
    GRCORE_FrameKind kind = GRCORE_FRAME_GUEST;
    EXPECT_EQ(grcore_stack_frame_kind(s, top, &kind), GRCORE_OK);
    if (kind == GRCORE_FRAME_GUEST && grcore_stack_frame_count(s) == 3) {
      // Function 9: slot 0 counts its iterations.
      uint64_t i = 0;
      grcore_stack_slot_get(s, top, 0, &i);
      while (i < t->n) {
        grcore_stack_slot_set(s, top, 0, ++i);
        grcore_context_charge_fuel(c, 1);
        GRCORE_Verdict v = grcore_stack_poll(c, 9, i);
        t->max_activations = std::max(t->max_activations, grcore_activation_count(s));
        if (v == GRCORE_VERDICT_PAUSE) {
          return GRCORE_STEP_PAUSED;
        }
        if (v == GRCORE_VERDICT_UNWIND) {
          return tiny_unwound(s);
        }
      }
      EXPECT_EQ(grcore_stack_pop(s), GRCORE_OK);
      GRCORE_FrameRef record = grcore_stack_top(s);
      EXPECT_EQ(grcore_continuation_deliver(s, record, GRCORE_CALLEE_RETURNED, i * 0x100),
          GRCORE_OK);
      continue;
    }
    if (kind == GRCORE_FRAME_BOUNDARY) {
      GRCORE_Continuation rec;
      EXPECT_EQ(grcore_continuation_read(s, top, &rec), GRCORE_OK);
      EXPECT_EQ(rec.status, GRCORE_CALLEE_RETURNED);
      EXPECT_EQ(grcore_continuation_value(s, top, 0, &t->seen_saved), GRCORE_OK);
      t->seen_result = rec.delivered;
      GRCORE_FrameRef below;
      EXPECT_EQ(grcore_continuation_resume(s, top, &below), GRCORE_OK);
      // Continuation 0 runs, once.
      t->continuation_runs++;
      EXPECT_EQ(grcore_stack_callback_position(s, below, &t->in_continuation),
          GRCORE_OK);
      EXPECT_EQ(grcore_stack_callback_end(s, below), GRCORE_OK);
      EXPECT_EQ(grcore_stack_pop(s), GRCORE_OK);
      return GRCORE_STEP_FINISHED;
    }
    ADD_FAILURE() << "the tiny engine lost its place";
    return GRCORE_STEP_FINISHED;
  }
}

} // namespace

TEST(Continuation, ASecondEnginePausesAtEveryPollOfTheCalleeAndFinishesOnAnotherThread) {
  // No fuel: every poll of the callee, which charges one unit, pauses, and
  // each resume grants one more.
  StackWorld w(0);
  Tiny t;
  t.engine = w.alpha;
  GRCORE_Result r = GRCORE_ERR_INTERNAL;
  GRCORE_Outcome there = GRCORE_OUTCOME_PAUSED;
  size_t frames_on_arrival = 0;
  GRCORE_FrameKind under_top = GRCORE_FRAME_GUEST;
  int pauses = 0;
  MigrantThread migrant(w.ctx, [&] {
    GRCORE_Stack * s = grcore_context_stack(w.ctx);
    frames_on_arrival = grcore_stack_frame_count(s);
    grcore_stack_frame_kind(s, t.record, &under_top);
    while (there == GRCORE_OUTCOME_PAUSED && pauses < 100) {
      pauses++;
      grcore_context_set_fuel(w.ctx, grcore_context_fuel_limit(w.ctx) + 1);
      r = grcore_resume(w.ctx, &there);
      if (r != GRCORE_OK) {
        break;
      }
    }
    grcore_context_release(w.ctx);
  });
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, tiny_entry, &t, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  // Paused inside the callee, with the record under it and no C frame of the
  // callback anywhere.
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 3u);
  EXPECT_EQ(grcore_activation_count(w.stack), 0u);
  EXPECT_EQ(t.body_runs, 1);
  ASSERT_EQ(grcore_context_release(w.ctx), GRCORE_OK);
  migrant.go();
  ASSERT_TRUE(migrant.take_back());
  migrant.join();
  ASSERT_EQ(migrant.acquire_result(), GRCORE_OK);
  ASSERT_EQ(r, GRCORE_OK);
  EXPECT_EQ(there, GRCORE_OUTCOME_FINISHED);
  EXPECT_EQ(frames_on_arrival, 3u);
  EXPECT_EQ(under_top, GRCORE_FRAME_BOUNDARY);
  // One pause per poll of the callee, each followed by one resume here.
  EXPECT_EQ(static_cast<uint64_t>(pauses), t.n);
  // No step repeated: the body and the continuation each ran once.
  EXPECT_EQ(t.body_runs, 1);
  EXPECT_EQ(t.continuation_runs, 1);
  EXPECT_EQ(t.seen_saved, kSavedA);
  EXPECT_EQ(t.seen_result, t.n * 0x100);
  EXPECT_EQ(t.in_continuation.step, 2u);
  EXPECT_EQ(t.in_continuation.in_callback, 1u);
  EXPECT_EQ(t.in_continuation.continuation, 1u) << "continuation 0";
  EXPECT_EQ(t.max_activations, 0u);
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 0u);
  EXPECT_EQ(grcore_context_depth(w.ctx, GRCORE_DEPTH_GUEST), 0u);
}

TEST(Continuation, APendingCallbackPausedAtEveryPollOfItsCalleeSnapshotsAndFinishesElsewhere) {
  // RC-18: a boundary activation holding a pending callback is not a reason
  // to refuse a snapshot. The record is written by its callback id,
  // continuation index, dispatch step and values. Here the run pauses at every
  // poll of the callee; at each pause k a snapshot goes to bytes and is read
  // back at an odd address into a fresh group and context, which carries on
  // to the end. The callback's body never runs again and its continuation runs
  // exactly once, in the destination; the source is left where it was.
  const uint64_t n = 4;
  for (uint64_t k = 1; k <= n; k++) {
    StackWorld src(0);
    Tiny t;
    t.engine = src.alpha;
    t.n = n;
    GRCORE_Outcome outcome;
    ASSERT_EQ(grcore_run(src.ctx, tiny_entry, &t, &outcome), GRCORE_OK);
    for (uint64_t pause = 1; pause < k; pause++) {
      ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
      ASSERT_EQ(grcore_context_set_fuel(src.ctx, grcore_context_fuel_limit(src.ctx) + 1), GRCORE_OK);
      ASSERT_EQ(grcore_resume(src.ctx, &outcome), GRCORE_OK);
    }
    ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED) << k;
    ASSERT_EQ(grcore_stack_frame_count(src.stack), 3u);
    GRCORE_FrameKind kind = GRCORE_FRAME_GUEST;
    ASSERT_EQ(grcore_stack_frame_kind(src.stack, t.record, &kind), GRCORE_OK);
    ASSERT_EQ(kind, GRCORE_FRAME_BOUNDARY);

    Snap snap;
    ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &snap.s), GRCORE_OK) << k;
    size_t size = 0;
    const auto * bytes = static_cast<const unsigned char *>(grcore_snapshot_bytes(snap.s, &size));
    ASSERT_NE(bytes, nullptr);
    std::vector<unsigned char> moved(size + 1);
    std::memcpy(moved.data() + 1, bytes, size);
    Snap read;
    ASSERT_EQ(grcore_snapshot_from_bytes(moved.data() + 1, size, nullptr, &read.s, nullptr),
        GRCORE_OK);

    StackWorld dst(0);
    Tiny there;
    there.engine = dst.alpha;
    there.n = n;
    GRCORE_RestoreEnv env = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
    env.entry = tiny_entry;
    env.entry_state = &there;
    ASSERT_EQ(grcore_context_restore(dst.ctx, read.s, &env), GRCORE_OK) << k;
    ASSERT_EQ(grcore_context_state(dst.ctx), GRCORE_CONTEXT_PAUSED);
    GRCORE_FrameRef record = {0};
    {
      // The record arrived as data: the frame under the callee.
      size_t frames = grcore_stack_frame_count(dst.stack);
      ASSERT_EQ(frames, 3u);
      // Frames land at the offsets they had, so the source's names it.
      record = t.record;
      GRCORE_FrameKind arrived = GRCORE_FRAME_GUEST;
      ASSERT_EQ(grcore_stack_frame_kind(dst.stack, record, &arrived), GRCORE_OK);
      ASSERT_EQ(arrived, GRCORE_FRAME_BOUNDARY);
      GRCORE_Continuation c;
      ASSERT_EQ(grcore_continuation_read(dst.stack, record, &c), GRCORE_OK);
      EXPECT_EQ(c.callback, kCallback);
      EXPECT_EQ(c.continuation, 0u);
      EXPECT_EQ(c.step, 2u);
      EXPECT_EQ(c.status, GRCORE_CALLEE_RUNNING);
      EXPECT_EQ(c.value_count, 1u);
    }
    int pauses = 0;
    do {
      pauses++;
      ASSERT_EQ(grcore_context_set_fuel(dst.ctx, grcore_context_fuel_limit(dst.ctx) + 1), GRCORE_OK);
      ASSERT_EQ(grcore_resume(dst.ctx, &outcome), GRCORE_OK);
    } while (outcome == GRCORE_OUTCOME_PAUSED && pauses < 100);
    EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED) << k;
    EXPECT_EQ(static_cast<uint64_t>(pauses), n - k + 1) << "one pause per remaining poll";
    EXPECT_EQ(there.body_runs, 0) << "the callback's body is not run again";
    EXPECT_EQ(there.continuation_runs, 1);
    EXPECT_EQ(there.seen_result, n * 0x100) << "the callee's count survived the move";
    EXPECT_EQ(there.in_continuation.step, 2u);
    EXPECT_EQ(there.in_continuation.continuation, 1u) << "continuation 0";
    EXPECT_EQ(grcore_stack_frame_count(dst.stack), 0u);
    // The source is untouched by the take: still paused, inside the callee.
    EXPECT_EQ(t.continuation_runs, 0);
    EXPECT_EQ(grcore_stack_frame_count(src.stack), 3u);
  }
}

TEST(Continuation, ALimitUnwindOfAPausedCalleeRunsNoContinuation) {
  StackWorld w(0);
  Tiny t;
  t.engine = w.alpha;
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, tiny_entry, &t, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  ASSERT_EQ(grcore_context_terminate(w.ctx), GRCORE_OK);
  ASSERT_EQ(grcore_context_set_fuel(w.ctx, GRCORE_UNLIMITED), GRCORE_OK);
  GRCORE_Result r = grcore_resume(w.ctx, &outcome);
  EXPECT_EQ(r, GRCORE_ERR_LIMIT) << "a terminated run ends with the limit result";
  EXPECT_EQ(t.body_runs, 1);
  EXPECT_EQ(t.continuation_runs, 0);
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 0u);
  EXPECT_EQ(grcore_context_depth(w.ctx, GRCORE_DEPTH_GUEST), 0u);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

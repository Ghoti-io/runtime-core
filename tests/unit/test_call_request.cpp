/**
 * @file
 *
 * The call request (a/call_request.h, RC-3): a callback asks for guest code
 * and its engine takes the request into a continuation record, the same for
 * any engine and any callee engine. Refusals make or take nothing; a request
 * is a root until it is taken, never crosses a snapshot, and an unwind drops
 * it. A test-only engine runs the whole protocol with a resumable native and
 * a counting one, pausing at every poll of the callee.
 */

#include "test_helpers.h"

#include "../../src/a/guest_internal.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t kCallback = 0x5EC0DE0000000022ull;
constexpr uint64_t kCallee = 0xCA11EE0000000001ull;
constexpr uint64_t kArgA = 0xA1600000000000A1ull;
constexpr uint64_t kArgB = 0xA1600000000000B2ull;
constexpr uint64_t kSaved = 0x5A7ED00000000001ull;

GRCORE_FrameRef push_ok(GRCORE_Stack * s, GRCORE_EngineId e, size_t slots) {
  GRCORE_FrameRef f = {0};
  EXPECT_EQ(grcore_stack_push(s, e, slots, &f), GRCORE_OK);
  return f;
}

struct Snap {
  GRCORE_Snapshot * s = nullptr;
  ~Snap() { grcore_snapshot_release(s); }
};

/* An alpha frame at (7, 3), inside step 2 of a callback that is asking for
 * beta's callee with two arguments and one saved value. */
struct Asking {
  StackWorld w;
  GRCORE_FrameRef frame = {0};
  uint64_t args[2] = {kArgA, kArgB};
  uint64_t saved[1] = {kSaved};
  GRCORE_CallRequest request = {};
  Asking() {
    frame = push_ok(w.stack, w.alpha, 2);
    EXPECT_EQ(grcore_stack_poll(w.ctx, 7, 3), GRCORE_VERDICT_CONTINUE);
    EXPECT_EQ(grcore_stack_callback_begin(w.stack, frame, 2), GRCORE_OK);
    request.callee_engine = w.beta;
    request.callee = kCallee;
    request.args = args;
    request.arg_count = 2;
    request.callback = kCallback;
    request.continuation = 3;
    request.saved = saved;
    request.saved_count = 1;
  }
};

} // namespace

TEST(CallRequest, ATakenRequestIsARecordAndHandsBackTheArguments) {
  Asking a;
  EXPECT_FALSE(grcore_call_request_pending(a.w.stack));
  ASSERT_EQ(grcore_call_request(a.w.stack, &a.request), GRCORE_OK);
  // The words are copied: the callback's own may go.
  a.args[0] = a.args[1] = a.saved[0] = 0;
  EXPECT_TRUE(grcore_call_request_pending(a.w.stack));
  GRCORE_CallTarget t = {};
  ASSERT_EQ(grcore_call_request_peek(a.w.stack, &t), GRCORE_OK);
  EXPECT_EQ(t.callee_engine, a.w.beta);
  EXPECT_EQ(t.callee, kCallee);
  EXPECT_EQ(t.arg_count, 2u);
  EXPECT_EQ(grcore_stack_frame_count(a.w.stack), 1u) << "a request pushes nothing";
  uint64_t out[3] = {0, 0, 0x77};
  GRCORE_FrameRef record = {0};
  ASSERT_EQ(grcore_call_request_take(a.w.stack, 2, out, 3, &record), GRCORE_OK);
  EXPECT_EQ(out[0], kArgA);
  EXPECT_EQ(out[1], kArgB);
  EXPECT_EQ(out[2], 0x77u) << "only the arguments are written";
  EXPECT_FALSE(grcore_call_request_pending(a.w.stack));
  EXPECT_EQ(grcore_call_request_peek(a.w.stack, &t), GRCORE_ERR_INVALID);
  // The record is RC-1's, for the calling engine, on top.
  EXPECT_EQ(grcore_stack_top(a.w.stack).offset, record.offset);
  GRCORE_Continuation c;
  ASSERT_EQ(grcore_continuation_read(a.w.stack, record, &c), GRCORE_OK);
  EXPECT_EQ(c.engine, a.w.alpha);
  EXPECT_EQ(c.callback, kCallback);
  EXPECT_EQ(c.continuation, 3u);
  EXPECT_EQ(c.step, 2u);
  EXPECT_EQ(c.status, GRCORE_CALLEE_RUNNING);
  ASSERT_EQ(c.value_count, 1u);
  uint64_t v = 0;
  ASSERT_EQ(grcore_continuation_value(a.w.stack, record, 0, &v), GRCORE_OK);
  EXPECT_EQ(v, kSaved);
  // A second request may be made once the first is taken.
  ASSERT_EQ(grcore_call_request(a.w.stack, &a.request), GRCORE_OK);
  EXPECT_TRUE(grcore_call_request_pending(a.w.stack));
}

TEST(CallRequest, ARequestWithNoArgumentsOrSavedValuesTakesWithNoBuffer) {
  Asking a;
  a.request.args = nullptr;
  a.request.arg_count = 0;
  a.request.saved = nullptr;
  a.request.saved_count = 0;
  a.request.callee_engine = a.w.alpha;
  ASSERT_EQ(grcore_call_request(a.w.stack, &a.request), GRCORE_OK);
  GRCORE_FrameRef record = {0};
  ASSERT_EQ(grcore_call_request_take(a.w.stack, 0, nullptr, 0, &record), GRCORE_OK);
  GRCORE_Continuation c;
  ASSERT_EQ(grcore_continuation_read(a.w.stack, record, &c), GRCORE_OK);
  EXPECT_EQ(c.value_count, 0u);
  EXPECT_EQ(c.step, 0u);
}

TEST(CallRequest, ARefusedRequestMakesNone) {
  StackWorld w;
  const uint64_t one[] = {1};
  GRCORE_CallRequest r = {};
  r.callee_engine = w.alpha;
  r.callee = kCallee;
  r.args = one;
  r.arg_count = 1;
  r.saved = one;
  r.saved_count = 1;
  // No frame the callback runs for.
  EXPECT_EQ(grcore_call_request(w.stack, &r), GRCORE_ERR_INVALID);
  push_ok(w.stack, w.alpha, 1);
  EXPECT_EQ(grcore_call_request(nullptr, &r), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_call_request(w.stack, nullptr), GRCORE_ERR_INVALID);
  auto refused = [&](GRCORE_CallRequest bad, const char * why) {
    EXPECT_EQ(grcore_call_request(w.stack, &bad), GRCORE_ERR_INVALID) << why;
    EXPECT_FALSE(grcore_call_request_pending(w.stack)) << why;
  };
  GRCORE_CallRequest b = r;
  b.callee_engine = 0;
  refused(b, "engine zero");
  b = r;
  b.callee_engine = 3;
  refused(b, "an engine not registered");
  b = r;
  b.continuation = UINT32_MAX;
  refused(b, "a continuation c + 1 cannot carry");
  b = r;
  b.args = nullptr;
  refused(b, "no arguments with a count");
  b = r;
  b.saved = nullptr;
  refused(b, "no saved values with a count");
  b = r;
  b.arg_count = SIZE_MAX;
  refused(b, "more arguments than a frame holds");
  b = r;
  b.saved_count = SIZE_MAX;
  refused(b, "more saved values than a record holds");
  // The largest index that fits is accepted.
  b = r;
  b.continuation = UINT32_MAX - 1;
  EXPECT_EQ(grcore_call_request(w.stack, &b), GRCORE_OK);
  ASSERT_EQ(grcore_call_request_drop(w.stack), GRCORE_OK);
  // A non-owner.
  GRCORE_Result other = GRCORE_OK;
  std::thread([&] { other = grcore_call_request(w.stack, &r); }).join();
  EXPECT_EQ(other, GRCORE_ERR_INVALID);
  EXPECT_FALSE(grcore_call_request_pending(w.stack));
  // One at a time: a second is refused and the first is kept as it was.
  ASSERT_EQ(grcore_call_request(w.stack, &r), GRCORE_OK);
  GRCORE_CallRequest second = r;
  second.callee = 0x5EC0;
  EXPECT_EQ(grcore_call_request(w.stack, &second), GRCORE_ERR_INVALID);
  GRCORE_CallTarget t;
  ASSERT_EQ(grcore_call_request_peek(w.stack, &t), GRCORE_OK);
  EXPECT_EQ(t.callee, kCallee);
  EXPECT_FALSE(grcore_call_request_pending(nullptr));
  EXPECT_EQ(grcore_call_request_peek(w.stack, nullptr), GRCORE_ERR_INVALID);
}

TEST(CallRequest, ARefusedTakeKeepsTheRequestAndPushesNothing) {
  Asking a;
  uint64_t out[2];
  GRCORE_FrameRef record = {12345};
  EXPECT_EQ(grcore_call_request_take(a.w.stack, 2, out, 2, &record), GRCORE_ERR_INVALID)
      << "no request";
  ASSERT_EQ(grcore_call_request(a.w.stack, &a.request), GRCORE_OK);
  auto kept = [&](GRCORE_Result r, const char * why) {
    EXPECT_EQ(r, GRCORE_ERR_INVALID) << why;
    EXPECT_TRUE(grcore_call_request_pending(a.w.stack)) << why;
    EXPECT_EQ(grcore_stack_frame_count(a.w.stack), 1u) << why;
    EXPECT_EQ(record.offset, 12345u) << why;
  };
  kept(grcore_call_request_take(a.w.stack, 2, out, 1, &record), "too few words");
  kept(grcore_call_request_take(a.w.stack, 2, nullptr, 2, &record), "no buffer");
  kept(grcore_call_request_take(a.w.stack, 2, out, 2, nullptr), "no record out");
  kept(grcore_call_request_take(nullptr, 2, out, 2, &record), "no stack");
  GRCORE_Result other = GRCORE_OK;
  std::thread([&] {
    other = grcore_call_request_take(a.w.stack, 2, out, 2, &record);
  }).join();
  kept(other, "a non-owner");
  // The top frame is no longer the calling engine's.
  GRCORE_FrameRef beta = push_ok(a.w.stack, a.w.beta, 1);
  EXPECT_EQ(grcore_call_request_take(a.w.stack, 2, out, 2, &record), GRCORE_ERR_INVALID);
  EXPECT_TRUE(grcore_call_request_pending(a.w.stack));
  EXPECT_EQ(grcore_stack_top(a.w.stack).offset, beta.offset);
  ASSERT_EQ(grcore_stack_pop(a.w.stack), GRCORE_OK);
  ASSERT_EQ(grcore_call_request_take(a.w.stack, 2, out, 2, &record), GRCORE_OK);
}

TEST(CallRequest, ATakeBeyondTheDepthBudgetIsALimitAndKeepsTheRequest) {
  StackWorld w(GRCORE_UNLIMITED, GRCORE_UNLIMITED, GRCORE_DEFAULT_MEMORY_RESERVE, 1);
  push_ok(w.stack, w.alpha, 1);
  GRCORE_CallRequest r = {};
  r.callee_engine = w.alpha;
  ASSERT_EQ(grcore_call_request(w.stack, &r), GRCORE_OK);
  GRCORE_FrameRef record;
  EXPECT_EQ(grcore_call_request_take(w.stack, 0, nullptr, 0, &record), GRCORE_ERR_LIMIT);
  EXPECT_TRUE(grcore_call_request_pending(w.stack));
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 1u);
}

TEST(CallRequest, ADroppedRequestIsGone) {
  Asking a;
  EXPECT_EQ(grcore_call_request_drop(a.w.stack), GRCORE_ERR_INVALID) << "none made";
  ASSERT_EQ(grcore_call_request(a.w.stack, &a.request), GRCORE_OK);
  GRCORE_Result other = GRCORE_OK;
  std::thread([&] { other = grcore_call_request_drop(a.w.stack); }).join();
  EXPECT_EQ(other, GRCORE_ERR_INVALID);
  EXPECT_TRUE(grcore_call_request_pending(a.w.stack));
  ASSERT_EQ(grcore_call_request_drop(a.w.stack), GRCORE_OK);
  EXPECT_FALSE(grcore_call_request_pending(a.w.stack));
  EXPECT_EQ(grcore_call_request_drop(a.w.stack), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_call_request_drop(nullptr), GRCORE_ERR_INVALID);
  GRCORE_FrameRef record;
  uint64_t out[2];
  EXPECT_EQ(grcore_call_request_take(a.w.stack, 2, out, 2, &record), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_stack_frame_count(a.w.stack), 1u);
}

TEST(CallRequest, AnUnwindDropsTheRequest) {
  Asking a;
  ASSERT_EQ(grcore_call_request(a.w.stack, &a.request), GRCORE_OK);
  size_t popped = 0;
  ASSERT_EQ(grcore_unwind_all(a.w.stack, &popped), GRCORE_OK);
  EXPECT_FALSE(grcore_call_request_pending(a.w.stack));
}

TEST(CallRequest, NoSnapshotIsTakenWithARequestMade) {
  Asking a;
  ASSERT_EQ(grcore_call_request(a.w.stack, &a.request), GRCORE_OK);
  {
    Snap snap;
    EXPECT_NE(grcore_context_snapshot(a.w.ctx, nullptr, &snap.s), GRCORE_OK);
  }
  ASSERT_EQ(grcore_call_request_drop(a.w.stack), GRCORE_OK);
  Snap snap;
  EXPECT_EQ(grcore_context_snapshot(a.w.ctx, nullptr, &snap.s), GRCORE_OK)
      << "the control: the same stack with no request";
}

namespace {

const GRCORE_ValueCodec kEncCaller = {0x7, 0x1, ~uint64_t{0x7}, 0, 0};
const GRCORE_ValueCodec kEncCallee = {0x7, 0x2, ~uint64_t{0x7}, 0, 0};

GRCORE_SlotKind raw_kind(const GRCORE_AbstractFrame *, size_t) {
  return GRCORE_SLOT_RAW;
}

const GRCORE_EngineDescriptor kCaller = GRCORE_ENGINE_DESCRIPTOR_INIT_CODEC(
    &kEncCaller, "caller", raw_kind, nullptr, nullptr,
    GRCORE_ScopeInterface{nullptr, nullptr, nullptr},
    GRCORE_ConservativeDecoder{0, 0, 0}, nullptr, nullptr, nullptr, nullptr);
const GRCORE_EngineDescriptor kCallee2 = GRCORE_ENGINE_DESCRIPTOR_INIT_CODEC(
    &kEncCallee, "callee", raw_kind, nullptr, nullptr,
    GRCORE_ScopeInterface{nullptr, nullptr, nullptr},
    GRCORE_ConservativeDecoder{0, 0, 0}, nullptr, nullptr, nullptr, nullptr);

struct Coded {
  std::vector<uint64_t> values;
  std::vector<const GRCORE_ValueCodec *> codecs;
  GRCORE_Context * ctx = nullptr;
};

} // namespace

TEST(CallRequest, ARequestsWordsAreRootsEachInItsOwnEnginesEncoding) {
  RunWorld w;
  GRCORE_EngineId caller = 0;
  GRCORE_EngineId callee = 0;
  ASSERT_EQ(grcore_engine_register(w.ctx, &kCaller, &caller), GRCORE_OK);
  ASSERT_EQ(grcore_engine_register(w.ctx, &kCallee2, &callee), GRCORE_OK);
  GRCORE_Stack * s = grcore_context_stack(w.ctx);
  push_ok(s, caller, 1); // RAW slots only: every root below is the request's
  const uint64_t args[] = {kArgA, kArgB};
  const uint64_t saved[] = {kSaved};
  GRCORE_CallRequest r = {};
  r.callee_engine = callee;
  r.callee = kCallee;
  r.args = args;
  r.arg_count = 2;
  r.saved = saved;
  r.saved_count = 1;
  ASSERT_EQ(grcore_call_request(s, &r), GRCORE_OK);
  Coded seen;
  seen.ctx = w.ctx;
  GRCORE_RootVisitor v = {};
  v.user = &seen;
  v.slot = [](void * user, uint64_t * slot) {
    auto * c = static_cast<Coded *>(user);
    c->values.push_back(*slot);
    c->codecs.push_back(grcore_context_root_codec(c->ctx));
    *slot += 8; // a moving collector updates the request in place
  };
  const GRCORE_ValueCodec * before = grcore_context_root_codec(w.ctx);
  ASSERT_EQ(grcore_context_enumerate_roots(w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(seen.values, (std::vector<uint64_t>{kCallee, kArgA, kArgB, kSaved}));
  EXPECT_EQ(seen.codecs, (std::vector<const GRCORE_ValueCodec *>{
                             &kEncCallee, &kEncCallee, &kEncCallee, &kEncCaller}));
  EXPECT_EQ(grcore_context_root_codec(w.ctx), before) << "the codec is put back";
  GRCORE_CallTarget t;
  ASSERT_EQ(grcore_call_request_peek(s, &t), GRCORE_OK);
  EXPECT_EQ(t.callee, kCallee + 8);
  uint64_t out[2];
  GRCORE_FrameRef record;
  ASSERT_EQ(grcore_call_request_take(s, 1, out, 2, &record), GRCORE_OK);
  EXPECT_EQ(out[0], kArgA + 8);
  EXPECT_EQ(out[1], kArgB + 8);
  uint64_t value = 0;
  ASSERT_EQ(grcore_continuation_value(s, record, 0, &value), GRCORE_OK);
  EXPECT_EQ(value, kSaved + 8);
  // Taken, the request is no longer a root: the record's VALUE slots are,
  // the delivered value (zero, not yet delivered) and the saved one.
  seen.values.clear();
  seen.codecs.clear();
  ASSERT_EQ(grcore_context_enumerate_roots(w.ctx, &v), GRCORE_OK);
  EXPECT_EQ(seen.values, (std::vector<uint64_t>{0, kSaved + 8}));
}

namespace {

/* A test-only engine on alpha frames. Function 7's operation at offset 3
 * calls a resumable native at step 1: the native counts its runs, requests
 * callee 9 (an alpha function, or, `cross`, a beta one) with one argument, and
 * returns PENDING. The callee loops `n` times charging a unit of fuel and
 * polling, and returns its argument plus its count. The continuation counts
 * its runs and finishes. Every position is on the stack. */
struct Engine {
  GRCORE_EngineId alpha = 0;
  GRCORE_EngineId beta = 0;
  bool cross = false;
  uint64_t n = 4;
  int native_runs = 0;
  int continuation_runs = 0;
  uint64_t seen_saved = 0;
  uint64_t seen_result = 0;
};

enum NativeStatus { kOk, kPending };

NativeStatus resumable_native(GRCORE_Stack * s, Engine * e) {
  e->native_runs++;
  const uint64_t arg[] = {100};
  const uint64_t saved[] = {kSaved};
  GRCORE_CallRequest r = {};
  r.callee_engine = e->cross ? e->beta : e->alpha;
  r.callee = 9;
  r.args = arg;
  r.arg_count = 1;
  r.callback = kCallback;
  r.continuation = 0;
  r.saved = saved;
  r.saved_count = 1;
  EXPECT_EQ(grcore_call_request(s, &r), GRCORE_OK);
  return kPending;
}

GRCORE_Step engine_entry(GRCORE_Context * c, void * state) {
  auto * e = static_cast<Engine *>(state);
  GRCORE_Stack * s = grcore_context_stack(c);
  if (grcore_stack_frame_count(s) == 0) {
    GRCORE_FrameRef f;
    EXPECT_EQ(grcore_stack_push(s, e->alpha, 2, &f), GRCORE_OK);
    EXPECT_EQ(grcore_stack_poll(c, 7, 3), GRCORE_VERDICT_CONTINUE);
    EXPECT_EQ(grcore_stack_callback_begin(s, f, 1), GRCORE_OK);
    if (resumable_native(s, e) == kPending) {
      // The engine takes the request the same way whoever the callee is.
      GRCORE_CallTarget t;
      EXPECT_EQ(grcore_call_request_peek(s, &t), GRCORE_OK);
      uint64_t args[1];
      GRCORE_FrameRef record;
      EXPECT_EQ(grcore_call_request_take(s, 1, args, 1, &record), GRCORE_OK);
      GRCORE_FrameRef callee;
      EXPECT_EQ(grcore_stack_push(s, t.callee_engine, 2, &callee), GRCORE_OK);
      grcore_stack_slot_set(s, callee, 1, args[0]);
    }
  }
  for (;;) {
    GRCORE_FrameRef top = grcore_stack_top(s);
    GRCORE_FrameKind kind = GRCORE_FRAME_GUEST;
    EXPECT_EQ(grcore_stack_frame_kind(s, top, &kind), GRCORE_OK);
    if (kind == GRCORE_FRAME_GUEST && grcore_stack_frame_count(s) == 3) {
      uint64_t i = 0;
      grcore_stack_slot_get(s, top, 0, &i);
      while (i < e->n) {
        grcore_stack_slot_set(s, top, 0, ++i);
        grcore_context_charge_fuel(c, 1);
        GRCORE_Verdict v = grcore_stack_poll(c, 9, i);
        if (v == GRCORE_VERDICT_PAUSE) {
          return GRCORE_STEP_PAUSED;
        }
        if (v == GRCORE_VERDICT_UNWIND) {
          size_t popped;
          EXPECT_EQ(grcore_unwind_all(s, &popped), GRCORE_OK);
          return GRCORE_STEP_UNWOUND;
        }
      }
      uint64_t arg = 0;
      grcore_stack_slot_get(s, top, 1, &arg);
      EXPECT_EQ(grcore_stack_pop(s), GRCORE_OK);
      EXPECT_EQ(grcore_continuation_deliver(
                    s, grcore_stack_top(s), GRCORE_CALLEE_RETURNED, arg + i),
          GRCORE_OK);
      continue;
    }
    if (kind == GRCORE_FRAME_BOUNDARY) {
      GRCORE_Continuation rec;
      EXPECT_EQ(grcore_continuation_read(s, top, &rec), GRCORE_OK);
      EXPECT_EQ(grcore_continuation_value(s, top, 0, &e->seen_saved), GRCORE_OK);
      e->seen_result = rec.delivered;
      GRCORE_FrameRef below;
      EXPECT_EQ(grcore_continuation_resume(s, top, &below), GRCORE_OK);
      e->continuation_runs++;
      EXPECT_EQ(grcore_stack_callback_end(s, below), GRCORE_OK);
      EXPECT_EQ(grcore_stack_pop(s), GRCORE_OK);
      return GRCORE_STEP_FINISHED;
    }
    ADD_FAILURE() << "the engine lost its place";
    return GRCORE_STEP_FINISHED;
  }
}

} // namespace

TEST(CallRequest, AResumableNativePausedAtEveryPollOfItsCalleeRunsNoStepTwice) {
  for (bool cross : {false, true}) {
    StackWorld w(0); // every poll of the callee, which charges a unit, pauses
    Engine e;
    e.alpha = w.alpha;
    e.beta = w.beta;
    e.cross = cross;
    GRCORE_Outcome outcome;
    ASSERT_EQ(grcore_run(w.ctx, engine_entry, &e, &outcome), GRCORE_OK);
    ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
    EXPECT_FALSE(grcore_call_request_pending(w.stack)) << "taken before any poll";
    EXPECT_EQ(grcore_activation_count(w.stack), 0u);
    // A paused run with the record under the callee snapshots.
    {
      Snap snap;
      EXPECT_EQ(grcore_context_snapshot(w.ctx, nullptr, &snap.s), GRCORE_OK);
    }
    // The rest is resumed on another thread.
    GRCORE_Result r = GRCORE_ERR_INTERNAL;
    GRCORE_Outcome there = GRCORE_OUTCOME_PAUSED;
    int resumes = 0;
    MigrantThread migrant(w.ctx, [&] {
      while (there == GRCORE_OUTCOME_PAUSED && resumes < 100) {
        resumes++;
        grcore_context_set_fuel(w.ctx, grcore_context_fuel_limit(w.ctx) + 1);
        r = grcore_resume(w.ctx, &there);
        if (r != GRCORE_OK) {
          break;
        }
      }
      grcore_context_release(w.ctx);
    });
    ASSERT_EQ(grcore_context_release(w.ctx), GRCORE_OK);
    migrant.go();
    ASSERT_TRUE(migrant.take_back());
    migrant.join();
    ASSERT_EQ(r, GRCORE_OK) << cross;
    EXPECT_EQ(there, GRCORE_OUTCOME_FINISHED) << cross;
    EXPECT_EQ(static_cast<uint64_t>(resumes), e.n) << cross;
    EXPECT_EQ(e.native_runs, 1) << cross;
    EXPECT_EQ(e.continuation_runs, 1) << cross;
    EXPECT_EQ(e.seen_saved, kSaved) << cross;
    EXPECT_EQ(e.seen_result, 100u + e.n) << cross;
    EXPECT_EQ(grcore_stack_frame_count(w.stack), 0u) << cross;
  }
}

TEST(CallRequest, ATerminatedCalleeRunsNoContinuationAndLeavesNoRequest) {
  StackWorld w(0);
  Engine e;
  e.alpha = w.alpha;
  e.beta = w.beta;
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, engine_entry, &e, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  ASSERT_EQ(grcore_context_terminate(w.ctx), GRCORE_OK);
  ASSERT_EQ(grcore_context_set_fuel(w.ctx, GRCORE_UNLIMITED), GRCORE_OK);
  EXPECT_EQ(grcore_resume(w.ctx, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(e.native_runs, 1);
  EXPECT_EQ(e.continuation_runs, 0);
  EXPECT_FALSE(grcore_call_request_pending(w.stack));
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 0u);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

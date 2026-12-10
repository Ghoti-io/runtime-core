/**
 * @file
 *
 * The delivery entry for a rebuilt frame (RC-43): a frame rebuilt for the
 * interpreter in the middle of an operation names the dispatch step and the
 * value to finish it with, as a step-finish record pushed already delivered.
 * The interpreter finishes the step once, so the half that ran before the
 * rebuild (a getter called) never runs again, across a pause, a resume on
 * another thread and a snapshot.
 */

#include "test_helpers.h"

#include "../../src/a/guest_internal.h"
#include "../../src/b/context_internal.h"

#include <cstddef>
#include <cstring>
#include <thread>
#include <vector>

namespace {

struct Snap {
  GRCORE_Snapshot * s = nullptr;
  ~Snap() { grcore_snapshot_release(s); }
};

GRCORE_FrameRef push_ok(GRCORE_Stack * s, GRCORE_EngineId e, size_t slots) {
  GRCORE_FrameRef f = {0};
  EXPECT_EQ(grcore_stack_push(s, e, slots, &f), GRCORE_OK);
  return f;
}

constexpr uint32_t kStep = 4; // the operation's step whose finish is delivered

/* A test engine. Function 7's operation at offset 3 is `acc = acc + get()`:
 * step 4's first half calls a counting getter, its finish adds the result.
 * A stand-in compiled tier runs the first half and then exits (a forced
 * exit): it rebuilds the interpreter frame (slot 0 the accumulator, slot 2
 * how many operations are done; both RAW in alpha's layout, slot 1 an unused
 * VALUE) and names step 4's finish with the getter's
 * result. The interpreter then polls (where a pause may fall), finishes the
 * step from the record, and runs the remaining operations itself. Everything
 * lives on the guest stack, so the entry restarts from the stack alone. */
struct Engine {
  GRCORE_EngineId engine = 0;
  uint64_t ops = 3;
  int getter_runs = 0;
  int finishes = 0;
  bool raise = false;    // the getter raises instead
  bool raised = false;   // the interpreter raised it at the operation
  uint64_t result = 0;   // the accumulator when the last operation is done
  uint64_t getter_value(uint64_t done) { return 10 * (done + 1); }
};

GRCORE_Step engine_entry(GRCORE_Context * c, void * state) {
  auto * e = static_cast<Engine *>(state);
  GRCORE_Stack * s = grcore_context_stack(c);
  if (grcore_stack_frame_count(s) == 0) {
    // The compiled tier: the first half of operation 0, then a forced exit.
    e->getter_runs++;
    GRCORE_FrameRef f = push_ok(s, e->engine, 3);
    EXPECT_EQ(grcore_stack_poll(c, 7, 3), GRCORE_VERDICT_CONTINUE);
    GRCORE_FrameRef record;
    EXPECT_EQ(grcore_continuation_push_delivered(s, e->engine, kStep,
                  e->raise ? GRCORE_CALLEE_RAISED : GRCORE_CALLEE_RETURNED,
                  e->getter_value(0), nullptr, 0, &record),
        GRCORE_OK);
    (void)f;
  }
  for (int guard = 0;; guard++) {
    if (guard > 1000) {
      ADD_FAILURE() << "the test engine lost its place";
      return GRCORE_STEP_FINISHED;
    }
    // The interpreter, before dispatching the frame, charges and polls.
    grcore_context_charge_fuel(c, 1);
    GRCORE_Verdict v = grcore_stack_poll(c, 7, 3);
    if (v == GRCORE_VERDICT_PAUSE) {
      return GRCORE_STEP_PAUSED;
    }
    if (v == GRCORE_VERDICT_UNWIND) {
      size_t popped = 0;
      EXPECT_EQ(grcore_unwind_all(s, &popped), GRCORE_OK);
      return GRCORE_STEP_UNWOUND;
    }
    GRCORE_FrameRef top = grcore_stack_top(s);
    GRCORE_FrameKind kind = GRCORE_FRAME_GUEST;
    EXPECT_EQ(grcore_stack_frame_kind(s, top, &kind), GRCORE_OK);
    if (kind == GRCORE_FRAME_BOUNDARY) {
      GRCORE_Continuation rec;
      EXPECT_EQ(grcore_continuation_read(s, top, &rec), GRCORE_OK);
      EXPECT_EQ(rec.callback, GRCORE_CONTINUATION_STEP_FINISH);
      EXPECT_EQ(rec.step, kStep);
      GRCORE_FrameRef below;
      if (grcore_continuation_resume(s, top, &below) != GRCORE_OK) {
        ADD_FAILURE() << "the record could not be resumed";
        return GRCORE_STEP_FINISHED;
      }
      GRCORE_CallbackPosition p = {1, 1, 1, 1};
      EXPECT_EQ(grcore_stack_callback_position(s, below, &p), GRCORE_OK);
      EXPECT_EQ(p.in_callback, 0u) << "the finish runs outside any callback";
      e->finishes++;
      if (rec.status == GRCORE_CALLEE_RAISED) {
        e->raised = true;
        EXPECT_EQ(grcore_stack_pop(s), GRCORE_OK);
        return GRCORE_STEP_FINISHED;
      }
      // Step 4's finish: acc += the delivered value; one more op done.
      uint64_t acc = 0, done = 0;
      grcore_stack_slot_get(s, below, 0, &acc);
      grcore_stack_slot_get(s, below, 2, &done);
      grcore_stack_slot_set(s, below, 0, acc + rec.delivered);
      grcore_stack_slot_set(s, below, 2, done + 1);
      continue;
    }
    // The interpreter runs the remaining operations whole.
    uint64_t acc = 0, done = 0;
    grcore_stack_slot_get(s, top, 0, &acc);
    grcore_stack_slot_get(s, top, 2, &done);
    if (done == e->ops) {
      e->result = acc;
      EXPECT_EQ(grcore_stack_pop(s), GRCORE_OK);
      return GRCORE_STEP_FINISHED;
    }
    e->getter_runs++;
    grcore_stack_slot_set(s, top, 0, acc + e->getter_value(done));
    grcore_stack_slot_set(s, top, 2, done + 1);
  }
}

uint64_t expected_sum(Engine & e) {
  uint64_t sum = 0;
  for (uint64_t i = 0; i < e.ops; i++) {
    sum += e.getter_value(i);
  }
  return sum;
}

} // namespace

TEST(StepFinish, ARecordPushedDeliveredReadsBackOutsideAnyCallback) {
  StackWorld w;
  GRCORE_FrameRef f = push_ok(w.stack, w.alpha, 2);
  ASSERT_EQ(grcore_stack_poll(w.ctx, 7, 3), GRCORE_VERDICT_CONTINUE);
  // The rebuilt frame may have been inside a callback; the finish is not.
  ASSERT_EQ(grcore_stack_callback_begin(w.stack, f, 2), GRCORE_OK);
  const uint64_t saved[] = {11, 22};
  GRCORE_FrameRef r;
  ASSERT_EQ(grcore_continuation_push_delivered(
                w.stack, w.alpha, kStep, GRCORE_CALLEE_RETURNED, 99, saved, 2, &r),
      GRCORE_OK);
  GRCORE_Continuation c;
  ASSERT_EQ(grcore_continuation_read(w.stack, r, &c), GRCORE_OK);
  EXPECT_EQ(c.engine, w.alpha);
  EXPECT_EQ(c.callback, GRCORE_CONTINUATION_STEP_FINISH);
  EXPECT_EQ(c.continuation, 0u);
  EXPECT_EQ(c.step, kStep);
  EXPECT_EQ(c.status, GRCORE_CALLEE_RETURNED);
  EXPECT_EQ(c.delivered, 99u);
  EXPECT_EQ(c.value_count, 2u);
  uint64_t v = 0;
  ASSERT_EQ(grcore_continuation_value(w.stack, r, 1, &v), GRCORE_OK);
  EXPECT_EQ(v, 22u);
  GRCORE_PollIdentity id = {};
  ASSERT_EQ(grcore_stack_identity(w.stack, r, &id), GRCORE_OK);
  EXPECT_EQ(id.function, 7u);
  EXPECT_EQ(id.offset, 3u);
  GRCORE_CallbackPosition p = {9, 9, 9, 9};
  ASSERT_EQ(grcore_stack_callback_position(w.stack, r, &p), GRCORE_OK);
  EXPECT_EQ(p.in_callback, 0u);
  EXPECT_EQ(p.step, 0u);
  EXPECT_EQ(p.continuation, 0u);
  // Delivered at its push: a second delivery is refused.
  EXPECT_EQ(grcore_continuation_deliver(w.stack, r, GRCORE_CALLEE_RETURNED, 1),
      GRCORE_ERR_INVALID);
  GRCORE_FrameRef below;
  ASSERT_EQ(grcore_continuation_resume(w.stack, r, &below), GRCORE_OK);
  EXPECT_EQ(below.offset, f.offset);
  p = {9, 9, 9, 9};
  ASSERT_EQ(grcore_stack_callback_position(w.stack, below, &p), GRCORE_OK);
  EXPECT_EQ(p.in_callback, 0u);
  EXPECT_EQ(p.step, 0u);
  EXPECT_EQ(p.continuation, 0u);
}

TEST(StepFinish, RefusalsPushNothing) {
  StackWorld w;
  GRCORE_FrameRef r = {0};
  EXPECT_EQ(grcore_continuation_push_delivered(
                w.stack, w.alpha, kStep, GRCORE_CALLEE_RETURNED, 1, nullptr, 0, &r),
      GRCORE_ERR_INVALID) << "an empty stack";
  push_ok(w.stack, w.alpha, 1);
  EXPECT_EQ(grcore_continuation_push_delivered(
                w.stack, w.alpha, kStep, GRCORE_CALLEE_RUNNING, 1, nullptr, 0, &r),
      GRCORE_ERR_INVALID) << "not delivered";
  EXPECT_EQ(grcore_continuation_push_delivered(w.stack, w.alpha, kStep,
                static_cast<GRCORE_CalleeStatus>(3), 1, nullptr, 0, &r),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_push_delivered(
                w.stack, w.beta, kStep, GRCORE_CALLEE_RETURNED, 1, nullptr, 0, &r),
      GRCORE_ERR_INVALID) << "another engine's frame";
  EXPECT_EQ(grcore_continuation_push_delivered(
                w.stack, w.alpha, kStep, GRCORE_CALLEE_RETURNED, 1, nullptr, 1, &r),
      GRCORE_ERR_INVALID) << "values counted but absent";
  EXPECT_EQ(grcore_continuation_push_delivered(
                w.stack, w.alpha, kStep, GRCORE_CALLEE_RETURNED, 1, nullptr, 0, nullptr),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_continuation_push_delivered(
                nullptr, w.alpha, kStep, GRCORE_CALLEE_RETURNED, 1, nullptr, 0, &r),
      GRCORE_ERR_INVALID);
  GRCORE_Result other = GRCORE_OK;
  std::thread([&] {
    other = grcore_continuation_push_delivered(
        w.stack, w.alpha, kStep, GRCORE_CALLEE_RETURNED, 1, nullptr, 0, &r);
  }).join();
  EXPECT_EQ(other, GRCORE_ERR_INVALID) << "a non-owner";
  // The id is reserved: no callback's record and no request may use it.
  EXPECT_EQ(grcore_continuation_push(w.stack, w.alpha, GRCORE_CONTINUATION_STEP_FINISH,
                0, kStep, nullptr, 0, &r),
      GRCORE_ERR_INVALID);
  GRCORE_CallRequest req = {};
  req.callee_engine = w.alpha;
  req.callee = 1;
  req.callback = GRCORE_CONTINUATION_STEP_FINISH;
  EXPECT_EQ(grcore_call_request(w.stack, &req), GRCORE_ERR_INVALID);
  EXPECT_FALSE(grcore_call_request_pending(w.stack));
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 1u);
}

TEST(StepFinish, AnInterruptedRunFinishesTheStepOnceAndReachesTheSameResult) {
  Engine base;
  {
    StackWorld w;
    base.engine = w.alpha;
    GRCORE_Outcome outcome;
    ASSERT_EQ(grcore_run(w.ctx, engine_entry, &base, &outcome), GRCORE_OK);
    ASSERT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  }
  EXPECT_EQ(base.getter_runs, 3);
  EXPECT_EQ(base.finishes, 1);
  EXPECT_EQ(base.result, expected_sum(base));
  // No fuel: the interpreter's first poll, between the rebuild and the
  // finish, pauses; the resume is on another thread.
  StackWorld w(0);
  Engine e;
  e.engine = w.alpha;
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, engine_entry, &e, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  EXPECT_EQ(e.finishes, 0);
  ASSERT_EQ(grcore_context_release(w.ctx), GRCORE_OK);
  std::thread([&] {
    ASSERT_EQ(grcore_context_acquire(w.ctx), GRCORE_OK);
    ASSERT_EQ(grcore_context_set_fuel(w.ctx, GRCORE_UNLIMITED), GRCORE_OK);
    ASSERT_EQ(grcore_resume(w.ctx, &outcome), GRCORE_OK);
    EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
    ASSERT_EQ(grcore_context_release(w.ctx), GRCORE_OK);
  }).join();
  ASSERT_EQ(grcore_context_acquire(w.ctx), GRCORE_OK);
  EXPECT_EQ(e.getter_runs, base.getter_runs) << "the first half never ran twice";
  EXPECT_EQ(e.finishes, 1);
  EXPECT_EQ(e.result, base.result) << "the uninterrupted result";
}

TEST(StepFinish, TheRecordCrossesASnapshotAndTheRestoredRunFinishesTheStepOnce) {
  StackWorld src(0);
  Engine e;
  e.engine = src.alpha;
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(src.ctx, engine_entry, &e, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  Snap snap;
  ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &snap.s), GRCORE_OK);
  StackWorld dst;
  Engine d = e; // the host's own state, carried by the host
  d.engine = dst.alpha;
  GRCORE_RestoreEnv env = GRCORE_RESTORE_ENV_INIT(nullptr, nullptr, nullptr, nullptr, nullptr);
  env.entry = engine_entry;
  env.entry_state = &d;
  ASSERT_EQ(grcore_context_restore(dst.ctx, snap.s, &env), GRCORE_OK);
  GRCORE_FrameRef top = grcore_stack_top(dst.stack);
  GRCORE_Continuation c;
  ASSERT_EQ(grcore_continuation_read(dst.stack, top, &c), GRCORE_OK);
  EXPECT_EQ(c.callback, GRCORE_CONTINUATION_STEP_FINISH);
  EXPECT_EQ(c.step, kStep);
  EXPECT_EQ(c.status, GRCORE_CALLEE_RETURNED);
  // The delivered value is a reference, carried by the engine's codec (the
  // test engine has none, so its sum is not compared here).
  ASSERT_EQ(grcore_resume(dst.ctx, &outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  EXPECT_EQ(d.getter_runs, 3) << "1 before the rebuild, 2 after: never twice";
  EXPECT_EQ(d.finishes, 1);
  EXPECT_EQ(e.finishes, 0) << "the source never finished it";
}

TEST(StepFinish, ARaisedDeliveryIsRaisedAtTheOperation) {
  StackWorld w;
  Engine e;
  e.engine = w.alpha;
  e.raise = true;
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, engine_entry, &e, &outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  EXPECT_TRUE(e.raised);
  EXPECT_EQ(e.getter_runs, 1);
  EXPECT_EQ(e.finishes, 1);
}

TEST(StepFinish, ALimitUnwindPopsTheRecordAndFinishesNothing) {
  StackWorld w(0);
  Engine e;
  e.engine = w.alpha;
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, engine_entry, &e, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  ASSERT_EQ(grcore_context_terminate(w.ctx), GRCORE_OK);
  EXPECT_EQ(grcore_resume(w.ctx, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(e.finishes, 0);
  EXPECT_EQ(grcore_stack_frame_count(w.stack), 0u);
}

TEST(StepFinish, ARestoredStepFinishRecordIsCheckedByItsShape) {
  StackWorld src;
  push_ok(src.stack, src.alpha, 1);
  ASSERT_EQ(grcore_stack_poll(src.ctx, 7, 3), GRCORE_VERDICT_CONTINUE);
  GRCORE_FrameRef r;
  ASSERT_EQ(grcore_continuation_push_delivered(
                src.stack, src.alpha, kStep, GRCORE_CALLEE_RETURNED, 0, nullptr, 0, &r),
      GRCORE_OK);
  Snap snap;
  ASSERT_EQ(grcore_context_snapshot(src.ctx, nullptr, &snap.s), GRCORE_OK);
  const void * data = nullptr;
  size_t size = 0;
  ASSERT_EQ(grcore_snapshot_blob(snap.s, "runtime-core.guest", &data, &size), GRCORE_OK);
  std::vector<unsigned char> good(static_cast<const unsigned char *>(data),
      static_cast<const unsigned char *>(data) + size);
  // Slot 1 is the reserved callback id; slot 0 is a word before it, and the
  // header a header's size before slot 0.
  size_t at = SIZE_MAX;
  for (size_t i = 0; i + 8 <= good.size(); i++) {
    uint64_t w;
    w = get_le(good.data() + i, 8);
    if (w == GRCORE_CONTINUATION_STEP_FINISH) {
      at = i;
      break;
    }
  }
  ASSERT_NE(at, SIZE_MAX);
  const size_t slot0 = at - 8;
  const size_t header = slot0 - GRCORE_FRAME_HEADER;
  auto half = [](std::vector<unsigned char> & b, size_t off, uint32_t w) {
    put_le(b.data() + off, w, 4);
  };
  auto word = [](std::vector<unsigned char> & b, size_t off, uint64_t w) {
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
    Snap s2;
    EXPECT_EQ(grcore_context_snapshot(source.ctx, nullptr, &s2.s), GRCORE_OK);
    StackWorld dst;
    return grcore_context_restore(dst.ctx, s2.s, nullptr);
  };
  EXPECT_EQ(restore(good), GRCORE_OK) << "the control: a step-finish record restores";
  {
    auto b = good;
    word(b, slot0 + 8 * 4, GRCORE_CALLEE_RUNNING);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a step finish not delivered";
  }
  {
    auto b = good;
    word(b, slot0 + 8 * 2, 1);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a continuation index";
  }
  {
    auto b = good;
    half(b, header + offsetof(GRCORE_FrameHeader, in_callback), 1);
    half(b, header + offsetof(GRCORE_FrameHeader, step), kStep);
    half(b, header + offsetof(GRCORE_FrameHeader, continuation), 1);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a step finish inside a callback";
  }
  {
    auto b = good;
    word(b, slot0 + 8 * 3, UINT64_C(1) << 32);
    EXPECT_EQ(restore(b), GRCORE_ERR_CORRUPT) << "a step past 32 bits";
  }
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

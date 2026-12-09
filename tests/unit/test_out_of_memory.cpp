/**
 * @file
 *
 * Ending a run for allocator failure (RC-27): an engine whose allocation
 * failed where it cannot poll marks the run as unwinding for out of memory;
 * the run returns the limit result, the reason is readable, no handler runs
 * on the way out, and the next run starts with no reason.
 */

#include "test_helpers.h"

#include <vector>

namespace {

/* A test engine's `try`/`finally`: the body's allocation fails, the engine
 * marks the run and unwinds; a limit unwind runs no guest handler (AD-5), so
 * the finally does not run. */
struct TryFinally {
  bool finally_ran = false;
  GRCORE_Result marked = GRCORE_ERR_INTERNAL;
};
GRCORE_Step try_finally_entry(GRCORE_Context * c, void * state) {
  auto * t = static_cast<TryFinally *>(state);
  // try {
  void * p = nullptr; // the allocator returned NULL inside an opaque native
  if (p == nullptr) {
    t->marked = grcore_context_unwind_out_of_memory(c);
    if (grcore_context_unwind_reason(c) == GRCORE_UNWIND_OUT_OF_MEMORY) {
      return GRCORE_STEP_UNWOUND; // past the finally: a limit unwind
    }
  }
  // } finally {
  t->finally_ran = true;
  // }
  return GRCORE_STEP_FINISHED;
}

} // namespace

TEST(OutOfMemory, AnAllocatorFailureEndsTheRunWithTheLimitResultAndItsReason) {
  RunWorld w;
  EXPECT_EQ(grcore_context_unwind_reason(w.ctx), GRCORE_UNWIND_NONE);
  TryFinally t;
  GRCORE_Outcome outcome = GRCORE_OUTCOME_FINISHED;
  EXPECT_EQ(grcore_run(w.ctx, try_finally_entry, &t, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(t.marked, GRCORE_OK);
  EXPECT_FALSE(t.finally_ran);
  EXPECT_EQ(grcore_context_unwind_result(w.ctx), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_context_unwind_reason(w.ctx), GRCORE_UNWIND_OUT_OF_MEMORY);
  EXPECT_EQ(grcore_context_pause_key_count(w.ctx), 0u) << "no key asked for it";
  EXPECT_EQ(grcore_context_state(w.ctx), GRCORE_CONTEXT_PARKED);
  // The next run starts with no reason.
  Fn ok{[](GRCORE_Context *) { return GRCORE_STEP_FINISHED; }};
  ASSERT_EQ(grcore_run(w.ctx, fn_entry, &ok, &outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  EXPECT_EQ(grcore_context_unwind_reason(w.ctx), GRCORE_UNWIND_NONE);
  EXPECT_EQ(grcore_context_unwind_result(w.ctx), GRCORE_OK);
}

TEST(OutOfMemory, NoHandlerRunsAndALaterPollCannotUndoIt) {
  RunWorld w;
  Probe d{"d"};
  ASSERT_EQ(grcore_context_register(w.ctx, &kDecideKey, &d), GRCORE_OK);
  GRCORE_Verdict later = GRCORE_VERDICT_CONTINUE;
  GRCORE_Result later_runtime = GRCORE_OK;
  Fn fn{[&](GRCORE_Context * c) {
    EXPECT_EQ(grcore_context_unwind_out_of_memory(c), GRCORE_OK);
    // An engine that polls on its way out (it should not) still unwinds.
    EXPECT_EQ(grcore_context_terminate(c), GRCORE_OK); // forces a slow path
    later = GRCORE_POLL(c);
    later_runtime = grcore_runtime_poll(c, 0, GRCORE_HERE);
    return GRCORE_STEP_UNWOUND;
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(d.calls, 0);
  EXPECT_EQ(later, GRCORE_VERDICT_UNWIND);
  EXPECT_EQ(later_runtime, GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_context_unwind_reason(w.ctx), GRCORE_UNWIND_OUT_OF_MEMORY);
}

TEST(OutOfMemory, FinishingAfterItIsAnEngineFault) {
  RunWorld w;
  Fn fn{[&](GRCORE_Context * c) {
    EXPECT_EQ(grcore_context_unwind_out_of_memory(c), GRCORE_OK);
    return GRCORE_STEP_FINISHED; // would swallow the failure
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_INTERNAL);
}

TEST(OutOfMemory, APollsUnwindIsReportedAsAVerdict) {
  RunWorld w;
  ASSERT_EQ(grcore_context_terminate(w.ctx), GRCORE_OK);
  Fn fn{[&](GRCORE_Context * c) {
    EXPECT_EQ(GRCORE_POLL(c), GRCORE_VERDICT_UNWIND);
    return GRCORE_STEP_UNWOUND;
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_context_unwind_reason(w.ctx), GRCORE_UNWIND_VERDICT);
}

TEST(OutOfMemory, OutsideARunOrFromANonOwnerItIsRefused) {
  RunWorld w;
  EXPECT_EQ(grcore_context_unwind_out_of_memory(nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_unwind_out_of_memory(w.ctx), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_unwind_reason(w.ctx), GRCORE_UNWIND_NONE);
  EXPECT_EQ(grcore_context_unwind_reason(nullptr), GRCORE_UNWIND_NONE);
  // Paused: the host's own call has its own result to return.
  RunWorld p(0);
  Fn fn{[&](GRCORE_Context * c) {
    grcore_context_charge_fuel(c, 1);
    return GRCORE_POLL(c) == GRCORE_VERDICT_PAUSE ? GRCORE_STEP_PAUSED
                                                  : GRCORE_STEP_FINISHED;
  }};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(p.ctx, fn_entry, &fn, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  EXPECT_EQ(grcore_context_unwind_out_of_memory(p.ctx), GRCORE_ERR_INVALID);
  // From another thread, which does not own it.
  RunWorld r;
  GRCORE_Result other = GRCORE_OK;
  Fn fr{[&](GRCORE_Context * c) {
    std::thread([&] { other = grcore_context_unwind_out_of_memory(c); }).join();
    return GRCORE_STEP_FINISHED;
  }};
  ASSERT_EQ(grcore_run(r.ctx, fn_entry, &fr, &outcome), GRCORE_OK);
  EXPECT_EQ(other, GRCORE_ERR_INVALID);
}

TEST(OutOfMemory, InsideAPollHandlerItIsRefused) {
  RunWorld w;
  Probe d{"d"};
  GRCORE_Result inside = GRCORE_OK;
  d.extra = [&](GRCORE_Context * c, GRCORE_PollCall *) {
    inside = grcore_context_unwind_out_of_memory(c);
  };
  ASSERT_EQ(grcore_context_register(w.ctx, &kDecideKey, &d), GRCORE_OK);
  ASSERT_EQ(grcore_context_terminate(w.ctx), GRCORE_OK);
  Fn fn{[&](GRCORE_Context * c) {
    EXPECT_EQ(GRCORE_POLL(c), GRCORE_VERDICT_UNWIND);
    return GRCORE_STEP_UNWOUND;
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(inside, GRCORE_ERR_INVALID) << "a handler votes; it does not end the run";
  EXPECT_EQ(grcore_context_unwind_reason(w.ctx), GRCORE_UNWIND_VERDICT);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

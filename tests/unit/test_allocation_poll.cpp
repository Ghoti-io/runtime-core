/**
 * @file
 *
 * The allocation poll (RC-5, AD-21): an allocation the reserve cannot serve
 * takes a guest poll before it fails. The memory key asks to pause there, the
 * collector is asked to reclaim first, the host raises the budget and
 * resumes, and the engine retries the step it was at; an unwind, or a nested
 * activation that cannot pause, makes it a limit error.
 */

#include "test_helpers.h"

#include "../../src/b/context_internal.h"

#include <vector>

namespace {

/* A test engine whose operation is n dispatch steps, each allocating one
 * block from the context's allocator. A refused allocation puts the frame
 * back at the start of the step (nothing of the step is done yet) and takes
 * the allocation poll; a pause returns, and the resume retries the step. */
struct Stepper {
  size_t n = 8;
  size_t block = 1024;
  size_t step = 0;
  std::vector<void *> blocks;
  std::vector<int> completed; // per step: how many times it finished
  int pauses = 0;
  int refusals = 0;
  GRCORE_Location poll_at{nullptr, 0};
  ~Stepper() { EXPECT_TRUE(blocks.empty()) << "free_all before the context goes"; }
  void free_all(GRCORE_Context * c) {
    const GRCORE_Allocator * a = grcore_context_allocator(c);
    for (void * b : blocks) {
      a->free_fn(a->ctx, b);
    }
    blocks.clear();
  }
};

GRCORE_Step stepper_entry(GRCORE_Context * c, void * state) {
  auto * s = static_cast<Stepper *>(state);
  s->completed.resize(s->n);
  const GRCORE_Allocator * a = grcore_context_allocator(c);
  while (s->step < s->n) {
    void * b = a->malloc_fn(a->ctx, s->block);
    if (b == nullptr) {
      s->refusals++;
      s->poll_at = GRCORE_HERE;
      switch (grcore_allocation_poll(c, s->poll_at)) {
        case GRCORE_VERDICT_PAUSE:
          s->pauses++;
          return GRCORE_STEP_PAUSED; // the resume retries this step
        case GRCORE_VERDICT_UNWIND:
          return GRCORE_STEP_UNWOUND;
        case GRCORE_VERDICT_CONTINUE:
          ADD_FAILURE() << "an allocation poll never continues";
          return GRCORE_STEP_UNWOUND;
      }
    }
    s->blocks.push_back(b);
    s->completed[s->step]++;
    s->step++;
  }
  return GRCORE_STEP_FINISHED;
}

const GRCORE_Key * memory_key() { return grcore_core_key(GRCORE_REQUEST_MEMORY); }

struct Reclaim {
  int asked = 0;
};
void act_reclaim(GRCORE_Context *, void * value, GRCORE_PollCall * call) {
  if (grcore_pollcall_reclaim_requested(call)) {
    static_cast<Reclaim *>(value)->asked++;
  }
}
const GRCORE_Key kReclaimKey = GRCORE_KEY_INIT("reclaim", GRCORE_CARDINALITY_MANY,
    GRCORE_PHASE_ACT, nullptr, act_reclaim, nullptr, nullptr, nullptr, nullptr);

} // namespace

TEST(AllocationPoll, ARefusedAllocationPausesForMemoryAndTheResumeRetriesTheStep) {
  // Room for a few blocks and no reserve: refusals come early and often.
  RunWorld w(GRCORE_UNLIMITED, GRCORE_UNLIMITED, 0);
  uint64_t in_use_before = grcore_context_memory_in_use(w.ctx);
  ASSERT_EQ(grcore_context_set_memory_bytes(w.ctx, in_use_before + 3 * 1024 + 512),
      GRCORE_OK);
  Reclaim reclaim;
  ASSERT_EQ(grcore_context_register(w.ctx, &kReclaimKey, &reclaim), GRCORE_OK);
  Stepper s;
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, stepper_entry, &s, &outcome), GRCORE_OK);
  int resumes = 0;
  while (outcome == GRCORE_OUTCOME_PAUSED) {
    ASSERT_LT(++resumes, 100);
    // The reason is the memory key, at the step's allocation poll.
    ASSERT_EQ(grcore_context_pause_key_count(w.ctx), 1u);
    EXPECT_EQ(grcore_context_pause_key(w.ctx, 0), memory_key());
    EXPECT_EQ(grcore_context_pause_location(w.ctx).line, s.poll_at.line);
    EXPECT_GT(grcore_context_memory_refusals(w.ctx), 0u);
    // The host raises the budget and resumes.
    ASSERT_EQ(grcore_context_set_memory_bytes(
                  w.ctx, grcore_context_memory_limit(w.ctx) + 2 * 1024 + 512),
        GRCORE_OK);
    ASSERT_EQ(grcore_resume(w.ctx, &outcome), GRCORE_OK);
  }
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  EXPECT_GT(s.pauses, 1);
  EXPECT_EQ(s.pauses, s.refusals) << "every refusal paused, none continued";
  EXPECT_EQ(s.pauses, resumes);
  EXPECT_EQ(reclaim.asked, s.pauses) << "the collector had its chance first";
  EXPECT_EQ(s.blocks.size(), s.n);
  EXPECT_EQ(s.completed, std::vector<int>(s.n, 1)) << "no step ran twice";
  s.free_all(w.ctx);
}

TEST(AllocationPoll, InsideANestedActivationThatCannotPauseItIsALimitError) {
  RunWorld w(GRCORE_UNLIMITED, GRCORE_UNLIMITED, 0);
  ASSERT_EQ(grcore_context_set_memory_bytes(w.ctx, grcore_context_memory_in_use(w.ctx)),
      GRCORE_OK);
  GRCORE_Verdict v = GRCORE_VERDICT_CONTINUE;
  Fn fn{[&](GRCORE_Context * c) {
    EXPECT_EQ(grcore_context_nested_enter(c), GRCORE_OK);
    v = grcore_allocation_poll(c, GRCORE_HERE);
    EXPECT_EQ(grcore_context_nested_leave(c), GRCORE_OK);
    return GRCORE_STEP_UNWOUND;
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(v, GRCORE_VERDICT_UNWIND);
  ASSERT_EQ(grcore_context_pause_key_count(w.ctx), 1u);
  EXPECT_EQ(grcore_context_pause_key(w.ctx, 0), memory_key());
}

TEST(AllocationPoll, ATerminatePendingThereUnwinds) {
  RunWorld w;
  ASSERT_EQ(grcore_context_terminate(w.ctx), GRCORE_OK);
  GRCORE_Verdict v = GRCORE_VERDICT_CONTINUE;
  Fn fn{[&](GRCORE_Context * c) {
    v = grcore_allocation_poll(c, GRCORE_HERE);
    return GRCORE_STEP_UNWOUND;
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(v, GRCORE_VERDICT_UNWIND);
  ASSERT_EQ(grcore_context_pause_key_count(w.ctx), 1u);
  EXPECT_EQ(grcore_context_pause_key(w.ctx, 0), grcore_core_key(GRCORE_REQUEST_TERMINATE))
      << "the unwind wins over the memory key's pause";
}

TEST(AllocationPoll, ItTakesTheSlowPathWithNothingPendingAndTakesADeferredPause) {
  RunWorld w;
  bool deferred_after = true;
  GRCORE_Verdict v = GRCORE_VERDICT_CONTINUE;
  Fn fn{[&](GRCORE_Context * c) {
    EXPECT_EQ(__atomic_load_n(&c->request_word, __ATOMIC_RELAXED), 0u);
    v = grcore_allocation_poll(c, GRCORE_HERE);
    deferred_after = grcore_context_pause_deferred(c);
    return GRCORE_STEP_PAUSED;
  }};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  EXPECT_EQ(v, GRCORE_VERDICT_PAUSE);
  EXPECT_FALSE(deferred_after);
  // A later ordinary poll does not pause for memory: the vote was the
  // allocation poll's alone.
  bool resumed_continue = false;
  fn.body = [&](GRCORE_Context * c) {
    resumed_continue = GRCORE_POLL(c) == GRCORE_VERDICT_CONTINUE;
    return GRCORE_STEP_FINISHED;
  };
  ASSERT_EQ(grcore_resume(w.ctx, &outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  EXPECT_TRUE(resumed_continue);
}

TEST(AllocationPoll, OutsideARunOrFromANonOwnerItIsRefused) {
  RunWorld w;
  EXPECT_EQ(grcore_allocation_poll(nullptr, GRCORE_HERE), GRCORE_VERDICT_UNWIND);
  EXPECT_EQ(grcore_allocation_poll(w.ctx, GRCORE_HERE), GRCORE_VERDICT_UNWIND);
  EXPECT_EQ(grcore_context_unwind_result(w.ctx), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_state(w.ctx), GRCORE_CONTEXT_PARKED);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

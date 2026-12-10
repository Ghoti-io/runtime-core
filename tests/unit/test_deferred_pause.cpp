/**
 * @file
 *
 * The runtime poll defers a pause to the next poll of a guest frame (RC-4):
 * a native is never paused and never unwound for a pause; what asked for the
 * pause is asked again; handlers act on it once; a kernel that reads the
 * deferred pause at a work-unit boundary pauses within its work bound and
 * resumes to the uninterrupted result; unwind verdicts still act at once.
 */

#include "test_helpers.h"

#include "../../src/b/context_internal.h"

#include <thread>
#include <vector>

namespace {

/* A DECIDE service that, as the debugger's does, clears its own request in
 * its handler and votes pause. */
struct Service {
  GRCORE_RequestKind kind = 0;
  GRCORE_Verdict vote = GRCORE_VERDICT_PAUSE;
  int asked = 0;
};
void service_decide(GRCORE_Context * c, void * value, GRCORE_PollCall * call) {
  auto * s = static_cast<Service *>(value);
  if (!grcore_pollcall_pending(call, s->kind)) {
    return;
  }
  s->asked++;
  EXPECT_EQ(grcore_context_clear_request(c, s->kind), GRCORE_OK);
  if (s->vote != GRCORE_VERDICT_CONTINUE) {
    grcore_pollcall_vote(call, s->vote);
  }
}
const GRCORE_Key kServiceKey = GRCORE_KEY_INIT("service", GRCORE_CARDINALITY_MANY,
    GRCORE_PHASE_DECIDE, nullptr, service_decide, nullptr, nullptr, nullptr, nullptr);
const GRCORE_Key kQuietKey = GRCORE_KEY_INIT("quiet", GRCORE_CARDINALITY_MANY,
    GRCORE_PHASE_DECIDE, nullptr, service_decide, nullptr, nullptr, nullptr, nullptr);

/* An ACT handler that records the verdict it is told at each poll. */
struct Acts {
  std::vector<GRCORE_Verdict> told;
};
void act_record(GRCORE_Context *, void * value, GRCORE_PollCall * call) {
  static_cast<Acts *>(value)->told.push_back(grcore_pollcall_verdict(call));
}
const GRCORE_Key kActRecord = GRCORE_KEY_INIT("act-record", GRCORE_CARDINALITY_MANY,
    GRCORE_PHASE_ACT, nullptr, act_record, nullptr, nullptr, nullptr, nullptr);

} // namespace

TEST(DeferredPause, AServiceThatClearsItsOwnRequestIsAskedAgainAtTheGuestPoll) {
  RunWorld w;
  Service s;
  Service quiet;
  quiet.vote = GRCORE_VERDICT_CONTINUE;
  ASSERT_EQ(grcore_context_register(w.ctx, &kServiceKey, &s), GRCORE_OK);
  ASSERT_EQ(grcore_context_register(w.ctx, &kQuietKey, &quiet), GRCORE_OK);
  ASSERT_EQ(grcore_context_request_kind(w.ctx, &kServiceKey, &s.kind), GRCORE_OK);
  ASSERT_EQ(grcore_context_request_kind(w.ctx, &kQuietKey, &quiet.kind), GRCORE_OK);
  GRCORE_Port * p;
  ASSERT_EQ(grcore_context_port(w.ctx, &p), GRCORE_OK);
  ASSERT_EQ(grcore_port_post(p, s.kind), GRCORE_OK);
  ASSERT_EQ(grcore_port_post(p, quiet.kind), GRCORE_OK);
  GRCORE_Result native = GRCORE_ERR_INTERNAL;
  bool service_pending = false;
  bool quiet_pending = true;
  GRCORE_Verdict guest = GRCORE_VERDICT_CONTINUE;
  Fn fn{[&](GRCORE_Context * c) {
    native = grcore_runtime_poll(c, 0, GRCORE_HERE);
    // The voter's request is pending again; the one that did not vote stays
    // cleared, as it would have after any poll.
    service_pending = grcore_context_request_pending(c, s.kind);
    quiet_pending = grcore_context_request_pending(c, quiet.kind);
    guest = GRCORE_POLL(c);
    return GRCORE_STEP_PAUSED;
  }};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  EXPECT_EQ(native, GRCORE_OK);
  EXPECT_TRUE(service_pending);
  EXPECT_FALSE(quiet_pending);
  EXPECT_EQ(guest, GRCORE_VERDICT_PAUSE);
  EXPECT_EQ(s.asked, 2);
  EXPECT_EQ(quiet.asked, 1);
  EXPECT_FALSE(grcore_context_request_pending(w.ctx, s.kind)) << "taken";
  grcore_port_release(p);
}

TEST(DeferredPause, AServiceWhoseKindIsPastTheWordIsAskedAgainToo) {
  RunWorld w;
  Service filler;
  filler.vote = GRCORE_VERDICT_CONTINUE;
  ASSERT_EQ(grcore_context_register(w.ctx, &kQuietKey, &filler), GRCORE_OK);
  GRCORE_RequestKind k = 0;
  while (k < GRCORE_REQUEST_WORD_KINDS) {
    ASSERT_EQ(grcore_context_request_kind(w.ctx, &kQuietKey, &k), GRCORE_OK);
  }
  filler.kind = k; // in the overflow set, posted, and votes nothing
  Service s;
  ASSERT_EQ(grcore_context_register(w.ctx, &kServiceKey, &s), GRCORE_OK);
  ASSERT_EQ(grcore_context_request_kind(w.ctx, &kServiceKey, &s.kind), GRCORE_OK);
  ASSERT_GE(s.kind, GRCORE_REQUEST_WORD_KINDS) << "in the overflow set";
  GRCORE_Port * p;
  ASSERT_EQ(grcore_context_port(w.ctx, &p), GRCORE_OK);
  ASSERT_EQ(grcore_port_post(p, s.kind), GRCORE_OK);
  ASSERT_EQ(grcore_port_post(p, filler.kind), GRCORE_OK);
  bool pending = false;
  bool filler_pending = true;
  GRCORE_Verdict guest = GRCORE_VERDICT_CONTINUE;
  Fn fn{[&](GRCORE_Context * c) {
    EXPECT_EQ(grcore_runtime_poll(c, 0, GRCORE_HERE), GRCORE_OK);
    pending = grcore_context_request_pending(c, s.kind);
    filler_pending = grcore_context_request_pending(c, filler.kind);
    guest = GRCORE_POLL(c);
    return GRCORE_STEP_PAUSED;
  }};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_OK);
  EXPECT_TRUE(pending);
  EXPECT_FALSE(filler_pending) << "it did not vote, so it is not asked again";
  EXPECT_EQ(guest, GRCORE_VERDICT_PAUSE);
  EXPECT_EQ(s.asked, 2);
  EXPECT_EQ(filler.asked, 1);
  grcore_port_release(p);
}

TEST(DeferredPause, ActHandlersAreToldOfThePauseOnceWhenItIsTaken) {
  RunWorld w(5);
  Acts acts;
  ASSERT_EQ(grcore_context_register(w.ctx, &kActRecord, &acts), GRCORE_OK);
  Fn fn{[&](GRCORE_Context * c) {
    EXPECT_EQ(grcore_runtime_poll(c, 6, GRCORE_HERE), GRCORE_OK);
    EXPECT_EQ(grcore_runtime_poll(c, 1, GRCORE_HERE), GRCORE_OK);
    EXPECT_EQ(GRCORE_POLL(c), GRCORE_VERDICT_PAUSE);
    return GRCORE_STEP_PAUSED;
  }};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_OK);
  EXPECT_EQ(acts.told, (std::vector<GRCORE_Verdict>{GRCORE_VERDICT_CONTINUE,
                           GRCORE_VERDICT_CONTINUE, GRCORE_VERDICT_PAUSE}));
}

TEST(DeferredPause, AnUnwindVerdictInARuntimePollStillActsAtOnce) {
  RunWorld w;
  Service s;
  s.vote = GRCORE_VERDICT_UNWIND;
  ASSERT_EQ(grcore_context_register(w.ctx, &kServiceKey, &s), GRCORE_OK);
  ASSERT_EQ(grcore_context_request_kind(w.ctx, &kServiceKey, &s.kind), GRCORE_OK);
  GRCORE_Port * p;
  ASSERT_EQ(grcore_context_port(w.ctx, &p), GRCORE_OK);
  ASSERT_EQ(grcore_port_post(p, s.kind), GRCORE_OK);
  ASSERT_EQ(grcore_context_set_fuel(w.ctx, 0), GRCORE_OK); // a pause vote too
  GRCORE_Result native = GRCORE_OK;
  Fn fn{[&](GRCORE_Context * c) {
    native = grcore_runtime_poll(c, 1, GRCORE_HERE);
    EXPECT_FALSE(grcore_context_pause_deferred(c)) << "the unwind wins";
    return GRCORE_STEP_UNWOUND;
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(native, GRCORE_ERR_LIMIT);
  grcore_port_release(p);
}

TEST(DeferredPause, APauseDeferredInsideANestedActivationIsAnUnwindAtItsGuestPoll) {
  RunWorld w(5);
  GRCORE_Result native = GRCORE_ERR_INTERNAL;
  GRCORE_Verdict guest = GRCORE_VERDICT_CONTINUE;
  Fn fn{[&](GRCORE_Context * c) {
    EXPECT_EQ(grcore_context_nested_enter(c), GRCORE_OK);
    native = grcore_runtime_poll(c, 6, GRCORE_HERE);
    guest = GRCORE_POLL(c);
    EXPECT_EQ(grcore_context_nested_leave(c), GRCORE_OK);
    return GRCORE_STEP_UNWOUND;
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(native, GRCORE_OK) << "deferred, as anywhere";
  EXPECT_EQ(guest, GRCORE_VERDICT_UNWIND) << "AD-5: the nested poll cannot pause";
}

namespace {

/* A kernel: a native that sums 1..n, one unit of work per element, polling
 * every unit. At a work-unit boundary it reads the deferred pause and, being
 * resumable, returns there (its progress is its state, as a record's would
 * be); the engine's next guest poll takes the pause. */
struct Kernel {
  uint64_t n = 40;
  uint64_t next = 1;
  uint64_t sum = 0;
  uint64_t units_after_deferral = 0; // work done while a pause was owed
  int pauses = 0;
};
GRCORE_Step kernel_entry(GRCORE_Context * c, void * state) {
  auto * k = static_cast<Kernel *>(state);
  while (k->next <= k->n) {
    if (grcore_context_pause_deferred(c)) {
      // The engine's poll after the native returned PENDING.
      if (GRCORE_POLL(c) == GRCORE_VERDICT_PAUSE) {
        k->pauses++;
        return GRCORE_STEP_PAUSED;
      }
    }
    k->sum += k->next++;
    if (grcore_context_pause_deferred(c)) {
      k->units_after_deferral++;
    }
    if (grcore_runtime_poll(c, 1, GRCORE_HERE) != GRCORE_OK) {
      return GRCORE_STEP_UNWOUND;
    }
  }
  return GRCORE_STEP_FINISHED;
}

} // namespace

TEST(DeferredPause, AKernelUnderATinyBudgetPausesWithinItsWorkBoundAndResumesToTheSameSum) {
  for (uint64_t fuel : {uint64_t{1}, uint64_t{3}, uint64_t{7}}) {
    RunWorld w(fuel);
    Kernel k;
    GRCORE_Outcome outcome;
    ASSERT_EQ(grcore_run(w.ctx, kernel_entry, &k, &outcome), GRCORE_OK);
    int resumes = 0;
    while (outcome == GRCORE_OUTCOME_PAUSED) {
      ASSERT_LT(++resumes, 1000);
      ASSERT_EQ(grcore_context_set_fuel(w.ctx, grcore_context_fuel_used(w.ctx) + fuel),
          GRCORE_OK);
      ASSERT_EQ(grcore_resume(w.ctx, &outcome), GRCORE_OK);
    }
    EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED) << fuel;
    EXPECT_EQ(k.sum, k.n * (k.n + 1) / 2) << fuel;
    EXPECT_GT(k.pauses, 0) << fuel;
    EXPECT_EQ(k.units_after_deferral, 0u) << "it stops at the next unit boundary";
  }
}

TEST(DeferredPause, TerminateStopsALongNativeAtItsNextRuntimePoll) {
  RunWorld w;
  uint64_t units = 0;
  Fn fn{[&](GRCORE_Context * c) {
    for (;;) {
      units++;
      if (units == 10) {
        EXPECT_EQ(grcore_context_terminate(c), GRCORE_OK);
      }
      if (grcore_runtime_poll(c, 1, GRCORE_HERE) != GRCORE_OK) {
        return GRCORE_STEP_UNWOUND;
      }
      if (units > 1000) {
        return GRCORE_STEP_FINISHED;
      }
    }
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(units, 10u);
}

/* ---- The opaque runtime poll -------------------------------------------- */

TEST(OpaquePoll, APauseInAnOperationThatCannotPauseIsALimitUnwindWithItsKeys) {
  RunWorld w(5);
  Acts acts;
  ASSERT_EQ(grcore_context_register(w.ctx, &kActRecord, &acts), GRCORE_OK);
  GRCORE_Result native = GRCORE_OK;
  bool owed = true;
  Fn fn{[&](GRCORE_Context * c) {
    native = grcore_runtime_poll_opaque(c, 6, GRCORE_HERE);
    owed = grcore_context_pause_deferred(c);
    return GRCORE_STEP_UNWOUND;
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(native, GRCORE_ERR_LIMIT) << "not deferred: the work would run to its end";
  EXPECT_FALSE(owed);
  EXPECT_EQ(grcore_context_unwind_reason(w.ctx), GRCORE_UNWIND_VERDICT);
  ASSERT_EQ(grcore_context_pause_key_count(w.ctx), 1u);
  EXPECT_EQ(grcore_context_pause_key(w.ctx, 0), grcore_core_key(GRCORE_REQUEST_FUEL))
      << "the reason is the key that asked to pause";
  EXPECT_EQ(acts.told, (std::vector<GRCORE_Verdict>{GRCORE_VERDICT_UNWIND}))
      << "ACT handlers are told the unwind, once";
}

TEST(OpaquePoll, APauseAnEarlierRuntimePollDeferredUnwindsHere) {
  RunWorld w;
  Service s;
  ASSERT_EQ(grcore_context_register(w.ctx, &kServiceKey, &s), GRCORE_OK);
  ASSERT_EQ(grcore_context_request_kind(w.ctx, &kServiceKey, &s.kind), GRCORE_OK);
  GRCORE_Port * p;
  ASSERT_EQ(grcore_context_port(w.ctx, &p), GRCORE_OK);
  ASSERT_EQ(grcore_port_post(p, s.kind), GRCORE_OK);
  GRCORE_Result deferring = GRCORE_ERR_INTERNAL;
  GRCORE_Result opaque = GRCORE_OK;
  Fn fn{[&](GRCORE_Context * c) {
    deferring = grcore_runtime_poll(c, 0, GRCORE_HERE);
    opaque = grcore_runtime_poll_opaque(c, 0, GRCORE_HERE);
    return GRCORE_STEP_UNWOUND;
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(deferring, GRCORE_OK);
  EXPECT_EQ(opaque, GRCORE_ERR_LIMIT) << "the owed pause is asked again, and cannot be taken";
  EXPECT_EQ(s.asked, 2);
  grcore_port_release(p);
}

TEST(OpaquePoll, ItContinuesWhileNothingAsksAndTerminateAndTheOwnerRuleHold) {
  RunWorld w;
  uint64_t units = 0;
  GRCORE_Result other_thread = GRCORE_OK;
  Fn fn{[&](GRCORE_Context * c) {
    std::thread([&] { other_thread = grcore_runtime_poll_opaque(c, 1, GRCORE_HERE); }).join();
    for (;;) {
      units++;
      if (units == 10) {
        EXPECT_EQ(grcore_context_terminate(c), GRCORE_OK);
      }
      if (grcore_runtime_poll_opaque(c, 1, GRCORE_HERE) != GRCORE_OK) {
        return GRCORE_STEP_UNWOUND;
      }
      if (units > 1000) {
        return GRCORE_STEP_FINISHED;
      }
    }
  }};
  GRCORE_Outcome outcome;
  EXPECT_EQ(grcore_run(w.ctx, fn_entry, &fn, &outcome), GRCORE_ERR_LIMIT);
  EXPECT_EQ(units, 10u);
  EXPECT_EQ(other_thread, GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_fuel_used(w.ctx), 10u) << "work is charged; the other thread charged none";
  EXPECT_EQ(grcore_runtime_poll_opaque(nullptr, 1, GRCORE_HERE), GRCORE_ERR_INVALID);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

/**
 * @file
 *
 * The wait table (RC-12, b/wait.h): blocking waits, notify, waits a request
 * interrupts and a pause outlasts, asynchronous waits, their refusals and
 * teardown, lost-wakeup stress, and record and replay.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <algorithm>

#include "../../src/b/cond_clock_internal.h"
#include "../../src/b/context_internal.h"

#include <ghoti.io/runtime-core/b/recorder.h>
#include <ghoti.io/runtime-core/b/region.h>
#include <ghoti.io/runtime-core/b/seeds.h>
#include <ghoti.io/runtime-core/b/shared.h>
#include <ghoti.io/runtime-core/b/snapshot.h>
#include <ghoti.io/runtime-core/b/wait.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

namespace {

constexpr GRCORE_Capabilities kAll = GRCORE_CAPABILITY_SHARED_MEMORY | GRCORE_CAPABILITY_BLOCK;

struct World {
  GRCORE_Group * g = nullptr;
  GRCORE_Region * r = nullptr;
  explicit World(const GRCORE_Allocator * allocator = nullptr) {
    EXPECT_EQ(grcore_group_create(allocator, nullptr, &g), GRCORE_OK);
    EXPECT_EQ(grcore_group_seed(g, 7), GRCORE_OK);
    EXPECT_EQ(grcore_region_create(g, 64, 64, &r), GRCORE_OK);
  }
  ~World() {
    grcore_region_release(r);
    EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
  }
  uint32_t * word(size_t offset) const {
    return reinterpret_cast<uint32_t *>(static_cast<unsigned char *>(grcore_region_data(r)) + offset);
  }
  void store(size_t offset, uint32_t v) const { grcore_shared_atomic_store_u32(word(offset), v); }
};

GRCORE_Context * make(World & w, GRCORE_Capabilities caps, bool deterministic = false,
    bool attach = true) {
  GRCORE_Options * o = nullptr;
  EXPECT_EQ(grcore_options_create(nullptr, &o), GRCORE_OK);
  EXPECT_EQ(grcore_options_set_capabilities(o, caps), GRCORE_OK);
  EXPECT_EQ(grcore_options_set_deterministic(o, deterministic), GRCORE_OK);
  GRCORE_Context * c = nullptr;
  EXPECT_EQ(grcore_context_create(w.g, o, &c), GRCORE_OK);
  grcore_options_destroy(o);
  if (attach) {
    EXPECT_EQ(grcore_context_region_attach(c, w.r), GRCORE_OK);
  }
  return c;
}

/* Waits (bounded) until `n` waiters are queued at `offset`. */
bool queued(World & w, size_t offset, size_t n) {
  auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (grcore_region_waiters(w.r, offset) != n) {
    if (std::chrono::steady_clock::now() > until) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

/* Runs `body` as the guest of `c` on a thread of its own; the context comes
 * back to the calling thread when it is joined. */
struct Agent {
  GRCORE_Context * c;
  Fn fn;
  GRCORE_Result result = GRCORE_ERR_INTERNAL;
  GRCORE_Outcome outcome = GRCORE_OUTCOME_FINISHED;
  std::thread t;
  Agent(GRCORE_Context * ctx, std::function<GRCORE_Step(GRCORE_Context *)> body)
      : c(ctx), fn{std::move(body)} {
    EXPECT_EQ(grcore_context_release(c), GRCORE_OK);
    t = std::thread([this] {
      EXPECT_EQ(grcore_context_acquire(c), GRCORE_OK);
      result = grcore_run(c, fn_entry, &fn, &outcome);
      EXPECT_EQ(grcore_context_release(c), GRCORE_OK);
    });
  }
  void join() {
    t.join();
    EXPECT_EQ(grcore_context_acquire(c), GRCORE_OK);
  }
};

} // namespace

TEST(Wait, TheRefusalsQueueNothing) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  GRCORE_Context * no_block = make(w, GRCORE_CAPABILITY_SHARED_MEMORY);
  GRCORE_Region * other = nullptr;
  ASSERT_EQ(grcore_region_create(w.g, 64, 64, &other), GRCORE_OK);
  GRCORE_WaitOutcome out;
  // Outside a run.
  EXPECT_EQ(grcore_wait(c, w.r, 0, 4, 0, 0, &out), GRCORE_ERR_INVALID);
  Fn fn{[&](GRCORE_Context * ctx) {
    EXPECT_EQ(grcore_wait(ctx, other, 0, 4, 0, 0, &out), GRCORE_ERR_INVALID) << "not attached";
    EXPECT_EQ(grcore_wait(ctx, w.r, 2, 4, 0, 0, &out), GRCORE_ERR_INVALID) << "misaligned";
    EXPECT_EQ(grcore_wait(ctx, w.r, 4, 8, 0, 0, &out), GRCORE_ERR_INVALID) << "misaligned for 8";
    EXPECT_EQ(grcore_wait(ctx, w.r, 0, 2, 0, 0, &out), GRCORE_ERR_INVALID) << "width";
    EXPECT_EQ(grcore_wait(ctx, w.r, 64, 4, 0, 0, &out), GRCORE_ERR_INVALID) << "past the length";
    EXPECT_EQ(grcore_wait(ctx, w.r, 60, 8, 0, 0, &out), GRCORE_ERR_INVALID) << "straddles the end";
    EXPECT_EQ(grcore_wait(ctx, nullptr, 0, 4, 0, 0, &out), GRCORE_ERR_INVALID);
    EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, 0, nullptr), GRCORE_ERR_INVALID);
    uint64_t token = 0;
    EXPECT_EQ(grcore_wait_async(ctx, w.r, 0, 4, 0, GRCORE_REQUEST_FUEL, &out, &token), GRCORE_ERR_INVALID);
    EXPECT_EQ(grcore_wait_async(ctx, w.r, 0, 4, 0, GRCORE_REQUEST_MEMORY, &out, &token), GRCORE_ERR_INVALID);
    EXPECT_EQ(grcore_wait_async(ctx, w.r, 0, 4, 0, 40, &out, &token), GRCORE_ERR_INVALID) << "undefined kind";
    EXPECT_EQ(grcore_wait_async(ctx, w.r, 1, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &token), GRCORE_ERR_INVALID);
    EXPECT_EQ(grcore_wait_async(ctx, other, 0, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &token), GRCORE_ERR_INVALID);
    size_t woken = 0;
    EXPECT_EQ(grcore_wait_notify(ctx, other, 0, 1, &woken), GRCORE_ERR_INVALID);
    EXPECT_EQ(grcore_wait_notify(ctx, w.r, 64, 1, &woken), GRCORE_ERR_INVALID);
    EXPECT_EQ(grcore_wait_continue(ctx, 0, &out), GRCORE_ERR_INVALID) << "nothing interrupted";
    bool notified = false;
    EXPECT_EQ(grcore_wait_async_cancel(ctx, 99, &notified), GRCORE_ERR_INVALID);
    EXPECT_FALSE(grcore_wait_async_take(ctx, &token));
    return GRCORE_STEP_FINISHED;
  }};
  GRCORE_Outcome o;
  ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
  Fn nb{[&](GRCORE_Context * ctx) {
    EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, 0, &out), GRCORE_ERR_INVALID) << "no BLOCK";
    uint64_t token = 0;
    // waitAsync does not block, so it needs no capability.
    EXPECT_EQ(grcore_wait_async(ctx, w.r, 0, 4, 1, GRCORE_REQUEST_INTERRUPT, &out, &token), GRCORE_OK);
    EXPECT_EQ(out, GRCORE_WAIT_NOT_EQUAL);
    return GRCORE_STEP_FINISHED;
  }};
  ASSERT_EQ(grcore_run(no_block, fn_entry, &nb, &o), GRCORE_OK);
  EXPECT_EQ(grcore_region_waiters(w.r, 0), 0u);
  EXPECT_EQ(grcore_region_notify(nullptr, 0, 1, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_region_waiters(nullptr, 0), 0u);
  grcore_region_release(other);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(no_block), GRCORE_OK);
}

TEST(Wait, NotEqualAndTimedOutLeaveNothingQueued) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  w.store(8, 5);
  // The 8-byte word whose first half is 5 and second is 1, whatever the host's
  // byte order.
  const uint32_t halves[2] = {5, 1};
  uint64_t both = 0;
  std::memcpy(&both, halves, sizeof both);
  GRCORE_WaitOutcome a = GRCORE_WAIT_OK;
  GRCORE_WaitOutcome b = GRCORE_WAIT_OK;
  GRCORE_WaitOutcome c64 = GRCORE_WAIT_OK;
  GRCORE_WaitOutcome d64 = GRCORE_WAIT_OK;
  std::chrono::steady_clock::duration took{};
  Fn fn{[&](GRCORE_Context * ctx) {
    EXPECT_EQ(grcore_wait(ctx, w.r, 8, 4, 4, GRCORE_UNLIMITED, &a), GRCORE_OK);
    auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(grcore_wait(ctx, w.r, 8, 4, 5 | (UINT64_C(1) << 40), 20000000, &b), GRCORE_OK)
        << "a 4-byte wait compares the low 32 bits";
    took = std::chrono::steady_clock::now() - start;
    // An 8-byte word: offset 8 holds 5 and offset 12 holds 0.
    EXPECT_EQ(grcore_wait(ctx, w.r, 8, 8, both, 0, &c64), GRCORE_OK);
    // And with offset 12 holding 1, the whole word is equal.
    w.store(12, 1);
    EXPECT_EQ(grcore_wait(ctx, w.r, 8, 8, both, 0, &d64), GRCORE_OK);
    return GRCORE_STEP_FINISHED;
  }};
  GRCORE_Outcome o;
  ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
  EXPECT_EQ(a, GRCORE_WAIT_NOT_EQUAL);
  EXPECT_EQ(b, GRCORE_WAIT_TIMED_OUT);
  EXPECT_GE(took, std::chrono::milliseconds(15));
  EXPECT_EQ(c64, GRCORE_WAIT_NOT_EQUAL) << "the high half is compared too";
  EXPECT_EQ(d64, GRCORE_WAIT_TIMED_OUT) << "all 64 bits equal";
  EXPECT_EQ(grcore_region_waiters(w.r, 8), 0u);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, ANotifyWakesWaitersOldestFirstAndCountsThem) {
  World w;
  constexpr int kN = 3;
  std::vector<GRCORE_Context *> cs;
  std::vector<std::unique_ptr<Agent>> agents;
  std::mutex m;
  std::vector<int> order;
  std::vector<GRCORE_WaitOutcome> outs(kN, GRCORE_WAIT_REQUEST);
  for (int i = 0; i < kN; i++) {
    cs.push_back(make(w, kAll));
    agents.push_back(std::make_unique<Agent>(cs[static_cast<size_t>(i)], [&, i](GRCORE_Context * ctx) {
      EXPECT_EQ(grcore_wait(ctx, w.r, 16, 4, 0, GRCORE_UNLIMITED, &outs[static_cast<size_t>(i)]), GRCORE_OK);
      std::lock_guard<std::mutex> lock(m);
      order.push_back(i);
      return GRCORE_STEP_FINISHED;
    }));
    // Queue them one at a time, so that their order is known.
    ASSERT_TRUE(queued(w, 16, static_cast<size_t>(i) + 1));
  }
  size_t woken = 99;
  EXPECT_EQ(grcore_region_notify(w.r, 20, GRCORE_NOTIFY_ALL, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 0u) << "another offset";
  EXPECT_EQ(grcore_region_notify(w.r, 16, 0, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 0u) << "a count of zero";
  EXPECT_EQ(grcore_region_notify(w.r, 16, 1, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 1u);
  ASSERT_TRUE(queued(w, 16, 2));
  agents[0]->join();
  EXPECT_EQ(grcore_region_notify(w.r, 16, GRCORE_NOTIFY_ALL, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 2u);
  for (int i = 1; i < kN; i++) {
    agents[static_cast<size_t>(i)]->join();
  }
  EXPECT_EQ(order.front(), 0) << "the oldest first";
  for (int i = 0; i < kN; i++) {
    EXPECT_EQ(outs[static_cast<size_t>(i)], GRCORE_WAIT_OK) << i;
    EXPECT_EQ(agents[static_cast<size_t>(i)]->result, GRCORE_OK);
    ASSERT_EQ(grcore_context_destroy(cs[static_cast<size_t>(i)]), GRCORE_OK);
  }
  EXPECT_EQ(grcore_region_notify(w.r, 16, GRCORE_NOTIFY_ALL, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 0u);
}

TEST(Wait, TerminateStopsAWaiterWithNoTimeoutAndItsPlaceIsGivenUp) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  GRCORE_Port * port = nullptr;
  ASSERT_EQ(grcore_context_port(c, &port), GRCORE_OK);
  GRCORE_WaitOutcome out = GRCORE_WAIT_OK;
  GRCORE_Verdict verdict = GRCORE_VERDICT_CONTINUE;
  Agent a(c, [&](GRCORE_Context * ctx) {
    EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, GRCORE_UNLIMITED, &out), GRCORE_OK);
    verdict = GRCORE_POLL(ctx);
    return verdict == GRCORE_VERDICT_UNWIND ? GRCORE_STEP_UNWOUND : GRCORE_STEP_FINISHED;
  });
  ASSERT_TRUE(queued(w, 0, 1));
  EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_TERMINATE), GRCORE_OK);
  a.join();
  EXPECT_EQ(out, GRCORE_WAIT_REQUEST);
  EXPECT_EQ(verdict, GRCORE_VERDICT_UNWIND);
  EXPECT_NE(a.result, GRCORE_OK);
  EXPECT_EQ(grcore_region_waiters(w.r, 0), 0u) << "the run's end gave its place up";
  size_t woken = 9;
  EXPECT_EQ(grcore_region_notify(w.r, 0, 1, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 0u);
  grcore_port_release(port);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, APausedWaiterKeepsItsPlaceAndANotifyWhilePausedIsCounted) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  GRCORE_Port * port = nullptr;
  ASSERT_EQ(grcore_context_port(c, &port), GRCORE_OK);
  int phase = 0;
  GRCORE_WaitOutcome first = GRCORE_WAIT_OK;
  GRCORE_WaitOutcome second = GRCORE_WAIT_REQUEST;
  GRCORE_Result detach = GRCORE_OK;
  GRCORE_Result snap = GRCORE_OK;
  std::atomic<int> step{0};
  Fn fn{[&](GRCORE_Context * ctx) {
    if (phase == 0) {
      phase = 1;
      EXPECT_EQ(grcore_wait(ctx, w.r, 4, 4, 0, GRCORE_UNLIMITED, &first), GRCORE_OK);
      GRCORE_WaitOutcome again;
      EXPECT_EQ(grcore_wait(ctx, w.r, 8, 4, 0, 0, &again), GRCORE_ERR_INVALID)
          << "one wait at a time: the interrupted one is continued or abandoned";
      EXPECT_EQ(grcore_region_waiters(w.r, 8), 0u);
      EXPECT_EQ(GRCORE_POLL(ctx), GRCORE_VERDICT_PAUSE);
      return GRCORE_STEP_PAUSED;
    }
    EXPECT_EQ(grcore_wait_continue(ctx, 0, &second), GRCORE_OK);
    return GRCORE_STEP_FINISHED;
  }};
  ASSERT_EQ(grcore_context_release(c), GRCORE_OK);
  std::thread t([&] {
    EXPECT_EQ(grcore_context_acquire(c), GRCORE_OK);
    GRCORE_Outcome o;
    EXPECT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
    EXPECT_EQ(o, GRCORE_OUTCOME_PAUSED);
    // Paused, with the wait still queued: the region cannot be let go of
    // and the context cannot be saved.
    detach = grcore_context_region_detach(c, w.r);
    GRCORE_Snapshot * s = nullptr;
    snap = grcore_context_snapshot(c, nullptr, &s);
    step = 1;
    while (step.load() != 2) {
      std::this_thread::yield();
    }
    EXPECT_EQ(grcore_resume(c, &o), GRCORE_OK);
    EXPECT_EQ(o, GRCORE_OUTCOME_FINISHED);
    EXPECT_EQ(grcore_context_release(c), GRCORE_OK);
  });
  ASSERT_TRUE(queued(w, 4, 1));
  EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
  while (step.load() != 1) {
    std::this_thread::yield();
  }
  EXPECT_EQ(grcore_region_waiters(w.r, 4), 1u) << "still queued while paused";
  size_t woken = 0;
  EXPECT_EQ(grcore_region_notify(w.r, 4, GRCORE_NOTIFY_ALL, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 1u) << "the paused waiter is counted";
  step = 2;
  t.join();
  ASSERT_EQ(grcore_context_acquire(c), GRCORE_OK);
  EXPECT_EQ(first, GRCORE_WAIT_REQUEST);
  EXPECT_EQ(second, GRCORE_WAIT_OK) << "at once, with no time to wait";
  EXPECT_EQ(detach, GRCORE_ERR_INVALID);
  EXPECT_EQ(snap, GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_region_detach(c, w.r), GRCORE_OK) << "after the wait";
  grcore_port_release(port);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, ARunThatEndsWhileInterruptedOrAnAbandonGivesThePlaceUp) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  GRCORE_Port * port = nullptr;
  ASSERT_EQ(grcore_context_port(c, &port), GRCORE_OK);
  for (bool abandon : {false, true}) {
    GRCORE_WaitOutcome out = GRCORE_WAIT_OK;
    Agent a(c, [&](GRCORE_Context * ctx) {
      EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, GRCORE_UNLIMITED, &out), GRCORE_OK);
      if (abandon) {
        EXPECT_EQ(grcore_wait_abandon(ctx), GRCORE_OK);
        EXPECT_EQ(grcore_region_waiters(w.r, 0), 0u);
        EXPECT_EQ(grcore_wait_abandon(ctx), GRCORE_OK) << "again does nothing";
      }
      // The guest ends without polling: the time request was for this run.
      return GRCORE_STEP_FINISHED;
    });
    ASSERT_TRUE(queued(w, 0, 1));
    EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_TIME), GRCORE_OK);
    a.join();
    EXPECT_EQ(out, GRCORE_WAIT_REQUEST);
    EXPECT_EQ(a.result, GRCORE_OK);
    EXPECT_EQ(grcore_region_waiters(w.r, 0), 0u);
  }
  EXPECT_EQ(grcore_wait_abandon(nullptr), GRCORE_ERR_INVALID);
  grcore_port_release(port);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, AsynchronousWaitsResolveThroughTheirKindAndCancel) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  uint64_t t1 = 0;
  uint64_t t2 = 0;
  uint64_t t3 = 0;
  std::vector<uint64_t> taken;
  bool interrupted = false;
  bool n2 = true;
  bool n1 = false;
  Fn fn{[&](GRCORE_Context * ctx) {
    GRCORE_WaitOutcome out;
    EXPECT_EQ(grcore_wait_async(ctx, w.r, 24, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &t1), GRCORE_OK);
    EXPECT_EQ(out, GRCORE_WAIT_OK);
    EXPECT_EQ(grcore_wait_async(ctx, w.r, 24, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &t2), GRCORE_OK);
    EXPECT_EQ(grcore_wait_async(ctx, w.r, 32, 8, 0, GRCORE_REQUEST_INTERRUPT, &out, &t3), GRCORE_OK);
    EXPECT_NE(t1, t2);
    EXPECT_EQ(grcore_region_waiters(w.r, 24), 2u);
    // Notified from another thread: the first is resolved and the kind posted.
    std::thread([&] {
      size_t woken = 0;
      EXPECT_EQ(grcore_region_notify(w.r, 24, 1, &woken), GRCORE_OK);
      EXPECT_EQ(woken, 1u);
    }).join();
    interrupted = grcore_context_request_pending(ctx, GRCORE_REQUEST_INTERRUPT);
    EXPECT_EQ(grcore_context_clear_request(ctx, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
    uint64_t tok = 0;
    while (grcore_wait_async_take(ctx, &tok)) {
      taken.push_back(tok);
    }
    // The second times out: cancelled while queued.
    EXPECT_EQ(grcore_wait_async_cancel(ctx, t2, &n2), GRCORE_OK);
    EXPECT_EQ(grcore_region_waiters(w.r, 24), 0u);
    EXPECT_EQ(grcore_wait_async_cancel(ctx, t2, &n2), GRCORE_ERR_INVALID) << "gone";
    EXPECT_EQ(grcore_wait_async_cancel(ctx, t1, &n1), GRCORE_ERR_INVALID) << "taken";
    // The third is notified by the guest itself, then cancelled late.
    size_t woken = 0;
    EXPECT_EQ(grcore_wait_notify(ctx, w.r, 32, 5, &woken), GRCORE_OK);
    EXPECT_EQ(woken, 1u);
    EXPECT_EQ(grcore_wait_async_cancel(ctx, t3, &n1), GRCORE_OK);
    EXPECT_TRUE(grcore_wait_async_take(ctx, &tok)) << "a late cancel leaves it to be taken";
    EXPECT_EQ(tok, t3);
    EXPECT_FALSE(grcore_wait_async_take(ctx, &tok));
    return GRCORE_STEP_FINISHED;
  }};
  GRCORE_Outcome o;
  ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
  EXPECT_TRUE(interrupted);
  EXPECT_EQ(taken, std::vector<uint64_t>{t1});
  EXPECT_FALSE(n2) << "timed out";
  EXPECT_TRUE(n1) << "notified first";
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, DestroyingAContextWithWaitsQueuedOrResolvedLetsEverythingGo) {
  TrackingAllocator t;
  {
    World w(t.get());
    GRCORE_Context * c = make(w, kAll);
    GRCORE_Port * kept = nullptr;
    ASSERT_EQ(grcore_context_port(c, &kept), GRCORE_OK);
    Fn fn{[&](GRCORE_Context * ctx) {
      GRCORE_WaitOutcome out;
      uint64_t tok = 0;
      for (int i = 0; i < 3; i++) {
        EXPECT_EQ(grcore_wait_async(ctx, w.r, 0, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &tok), GRCORE_OK);
      }
      size_t woken = 0;
      EXPECT_EQ(grcore_wait_notify(ctx, w.r, 0, 1, &woken), GRCORE_OK); // one resolved, untaken
      return GRCORE_STEP_FINISHED;
    }};
    GRCORE_Outcome o;
    ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
    // An asynchronous wait outlives its context's membership of the region
    // (it holds a reference of its own); the context, with no region
    // attached, still cannot be saved while it waits.
    ASSERT_EQ(grcore_context_region_detach(c, w.r), GRCORE_OK);
    GRCORE_Snapshot * s = nullptr;
    EXPECT_EQ(grcore_context_snapshot(c, nullptr, &s), GRCORE_ERR_INVALID) << "waits outstanding";
    ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
    EXPECT_EQ(grcore_region_waiters(w.r, 0), 0u);
    // The resolved one is the port's until its last reference goes.
    grcore_port_release(kept);
  }
  EXPECT_EQ(t.live, 0);
}

TEST(Wait, AnAsynchronousWaitTheAllocatorRefusesQueuesNothing) {
  bool succeeded = false;
  for (long n = 1; n < 20 && !succeeded; n++) {
    TrackingAllocator t;
    {
      World w(t.get());
      GRCORE_Context * c = make(w, kAll);
      GRCORE_Result res = GRCORE_ERR_INTERNAL;
      Fn fn{[&](GRCORE_Context * ctx) {
        GRCORE_WaitOutcome out;
        uint64_t tok = 0;
        t.fail_at = t.calls + n;
        res = grcore_wait_async(ctx, w.r, 0, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &tok);
        t.fail_at = 0;
        return GRCORE_STEP_FINISHED;
      }};
      GRCORE_Outcome o;
      ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
      if (res == GRCORE_OK) {
        succeeded = true;
        EXPECT_EQ(grcore_region_waiters(w.r, 0), 1u);
      } else {
        EXPECT_EQ(res, GRCORE_ERR_OOM) << n;
        EXPECT_EQ(grcore_region_waiters(w.r, 0), 0u) << n;
      }
      ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
    }
    EXPECT_EQ(t.live, 0) << n;
  }
  EXPECT_TRUE(succeeded);
}

TEST(Wait, EveryNotifyCountIsAWaiterThatWasToldOk) {
  // Waiters with short timeouts race notifies of one waiter each, so that a
  // notify often lands between a timeout and its dequeue. Whatever the
  // interleaving, each waiter a notify counts must be told "ok", and only
  // those.
  World w;
  constexpr int kWaiters = 4;
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> oks{0};
  std::atomic<uint64_t> timeouts{0};
  std::vector<GRCORE_Context *> cs;
  std::vector<std::unique_ptr<Agent>> agents;
  for (int i = 0; i < kWaiters; i++) {
    cs.push_back(make(w, kAll));
    agents.push_back(std::make_unique<Agent>(cs.back(), [&](GRCORE_Context * ctx) {
      while (!stop.load()) {
        GRCORE_WaitOutcome out;
        EXPECT_EQ(grcore_wait(ctx, w.r, 56, 4, 0, 50000, &out), GRCORE_OK);
        if (out == GRCORE_WAIT_OK) {
          oks++;
        } else {
          EXPECT_EQ(out, GRCORE_WAIT_TIMED_OUT);
          timeouts++;
        }
      }
      return GRCORE_STEP_FINISHED;
    }));
  }
  uint64_t counted = 0;
  const auto start = std::chrono::steady_clock::now();
  // For 400 ms, and longer on a machine too busy to have shown both ends yet.
  for (uint64_t i = 0;; i++) {
    auto now = std::chrono::steady_clock::now();
    if (now - start > std::chrono::seconds(20) ||
        (now - start > std::chrono::milliseconds(400) && counted > 0 && timeouts.load() > 0)) {
      break;
    }
    size_t woken = 0;
    EXPECT_EQ(grcore_region_notify(w.r, 56, 1, &woken), GRCORE_OK);
    counted += woken;
    // From nothing to three timeouts apart: with no pause at all a notify can
    // reach every waiter before its timeout, and then nothing is raced.
    for (auto next = now + std::chrono::microseconds(i % 16 * 10);
         std::chrono::steady_clock::now() < next;) {
    }
  }
  stop = true;
  for (auto & a : agents) {
    a->join();
  }
  EXPECT_EQ(grcore_region_waiters(w.r, 56), 0u);
  EXPECT_EQ(oks.load(), counted);
  EXPECT_GT(counted, 0u);
  EXPECT_GT(timeouts.load(), 0u) << "the timeouts raced the notifies";
  for (GRCORE_Context * c : cs) {
    ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  }
}

namespace {

/* The forced interleavings: a hook on the wait table's points (tests only),
 * acting for one node. */
struct Forced {
  /* The one point this test forces; the others only count. */
  GRCORE_WaitPoint forcing;
  explicit Forced(GRCORE_WaitPoint p) : forcing(p) {}
  std::atomic<const GRCORE_WaitNode *> node{nullptr};
  std::atomic<int> sleeps{0};
  std::atomic<int> left{0};
  std::atomic<int> slept_after_signal{-1};
  std::atomic<long> woken_at_timeout{-1};
  std::atomic<bool> checked_once{false};
  std::atomic<bool> stored{false};
  std::atomic<bool> stored_before_queued{false};
  std::atomic<bool> marked{false};
  std::atomic<bool> returned{false};
  std::atomic<bool> returned_before_signal{false};
  World * w = nullptr;
  size_t offset = 0;
  std::thread storer;
};
Forced * forced = nullptr;

void forced_hook(GRCORE_WaitPoint point, const GRCORE_WaitNode * node) {
  Forced & f = *forced;
  if (node != f.node.load()) {
    return;
  }
  switch (point) {
  case GRCORE_WAIT_POINT_SLEEP:
    f.sleeps++;
    break;
  case GRCORE_WAIT_POINT_LEFT:
    f.left++;
    break;
  case GRCORE_WAIT_POINT_MARKED: {
    if (f.forcing != point) {
      break;
    }
    // Hold the notify, which has the node's port still to signal, until the
    // waiter has stopped sleeping by itself; then give it time to return,
    // which it must not do yet.
    f.marked = true;
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (f.left.load() == 0 && std::chrono::steady_clock::now() < until) {
      std::this_thread::yield();
    }
    until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    while (!f.returned.load() && std::chrono::steady_clock::now() < until) {
      std::this_thread::yield();
    }
    f.returned_before_signal = f.returned.load();
    break;
  }
  case GRCORE_WAIT_POINT_SIGNALLED: {
    if (f.forcing != point) {
      break;
    }
    // Hold the notify until the waiter has either stopped waiting or gone
    // back to sleep: the second is a wakeup lost.
    int at = f.sleeps.load();
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (f.sleeps.load() == at && f.left.load() == 0 &&
        std::chrono::steady_clock::now() < until) {
      std::this_thread::yield();
    }
    f.slept_after_signal = f.sleeps.load() > at ? 1 : 0;
    break;
  }
  case GRCORE_WAIT_POINT_TIMED_OUT: {
    if (f.forcing != point) {
      break;
    }
    size_t woken = 0;
    EXPECT_EQ(grcore_region_notify(f.w->r, f.offset, 1, &woken), GRCORE_OK);
    f.woken_at_timeout = static_cast<long>(woken);
    break;
  }
  case GRCORE_WAIT_POINT_CHECKED:
    if (f.forcing == point && !f.checked_once.exchange(true)) {
      // Another thread changes the word and notifies. Inside the critical
      // section it cannot finish until the node is queued; give it time.
      f.storer = std::thread([&f] {
        f.w->store(f.offset, 1);
        size_t woken = 0;
        EXPECT_EQ(grcore_region_notify(f.w->r, f.offset, 1, &woken), GRCORE_OK);
        f.stored = true;
      });
      auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
      while (!f.stored.load() && std::chrono::steady_clock::now() < until) {
        std::this_thread::yield();
      }
      f.stored_before_queued = f.stored.load();
    }
    break;
  case GRCORE_WAIT_POINT_VISITED:
    break;
  }
}

struct HookScope {
  explicit HookScope(Forced & f) {
    forced = &f;
    __atomic_store_n(&grcore_wait_test_hook, &forced_hook, __ATOMIC_RELEASE);
  }
  ~HookScope() {
    __atomic_store_n(&grcore_wait_test_hook, static_cast<GRCORE_WaitHook>(nullptr), __ATOMIC_RELEASE);
    forced = nullptr;
  }
};

} // namespace

TEST(Wait, ANotifyMarksTheWaiterBeforeItSignalsIt) {
  // The notify is held after its signal until the waiter has acted on it. A
  // notify that signalled before marking the node would find the waiter back
  // asleep, with nothing left to wake it.
  World w;
  GRCORE_Context * c = make(w, kAll);
  Forced f(GRCORE_WAIT_POINT_SIGNALLED);
  f.node = &c->wait_node;
  HookScope scope(f);
  GRCORE_WaitOutcome out = GRCORE_WAIT_REQUEST;
  Agent a(c, [&](GRCORE_Context * ctx) {
    EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, 300000000, &out), GRCORE_OK);
    return GRCORE_STEP_FINISHED;
  });
  ASSERT_TRUE(queued(w, 0, 1));
  size_t woken = 0;
  EXPECT_EQ(grcore_region_notify(w.r, 0, 1, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 1u);
  a.join();
  EXPECT_EQ(f.slept_after_signal.load(), 0) << "the waiter slept again after its signal";
  EXPECT_EQ(out, GRCORE_WAIT_OK);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, AWaiterThatTimesOutAfterItsMarkWaitsForTheNotifyToFinish) {
  // The notify still has to read the node and signal its port. A waiter that
  // returned on the mark alone could wait again on the same node, or destroy
  // its context, under it.
  World w;
  GRCORE_Context * c = make(w, kAll);
  Forced f(GRCORE_WAIT_POINT_MARKED);
  f.node = &c->wait_node;
  HookScope scope(f);
  GRCORE_WaitOutcome out = GRCORE_WAIT_REQUEST;
  Agent a(c, [&](GRCORE_Context * ctx) {
    EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, 300000000, &out), GRCORE_OK);
    f.returned = true;
    return GRCORE_STEP_FINISHED;
  });
  ASSERT_TRUE(queued(w, 0, 1));
  size_t woken = 0;
  EXPECT_EQ(grcore_region_notify(w.r, 0, 1, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 1u);
  a.join();
  EXPECT_TRUE(f.marked.load());
  EXPECT_GT(f.left.load(), 0);
  EXPECT_FALSE(f.returned_before_signal.load()) << "the wait returned while the notify held its node";
  EXPECT_EQ(out, GRCORE_WAIT_OK);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, AContinueThatSeesTheMarkWaitsForTheNotifyToFinish) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  GRCORE_Port * port = nullptr;
  ASSERT_EQ(grcore_context_port(c, &port), GRCORE_OK);
  Forced f(GRCORE_WAIT_POINT_MARKED);
  f.node = &c->wait_node;
  HookScope scope(f);
  GRCORE_WaitOutcome first = GRCORE_WAIT_OK;
  GRCORE_WaitOutcome second = GRCORE_WAIT_REQUEST;
  size_t woken = 0;
  std::thread notifier;
  Fn fn{[&](GRCORE_Context * ctx) {
    EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
    EXPECT_EQ(grcore_wait(ctx, w.r, 4, 4, 0, GRCORE_UNLIMITED, &first), GRCORE_OK);
    notifier = std::thread([&] {
      EXPECT_EQ(grcore_region_notify(w.r, 4, 1, &woken), GRCORE_OK);
    });
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!f.marked.load() && std::chrono::steady_clock::now() < until) {
      std::this_thread::yield();
    }
    EXPECT_EQ(grcore_wait_continue(ctx, GRCORE_UNLIMITED, &second), GRCORE_OK);
    f.returned = true;
    return GRCORE_STEP_FINISHED;
  }};
  GRCORE_Outcome o;
  EXPECT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
  notifier.join();
  EXPECT_TRUE(f.marked.load());
  EXPECT_EQ(first, GRCORE_WAIT_REQUEST);
  EXPECT_EQ(second, GRCORE_WAIT_OK);
  EXPECT_EQ(woken, 1u);
  EXPECT_FALSE(f.returned_before_signal.load()) << "the continue returned while the notify held its node";
  grcore_port_release(port);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, ANotifyBetweenATimeoutAndItsDequeueIsAnOk) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  Forced f(GRCORE_WAIT_POINT_TIMED_OUT);
  f.node = &c->wait_node;
  f.w = &w;
  f.offset = 12;
  HookScope scope(f);
  GRCORE_WaitOutcome out = GRCORE_WAIT_REQUEST;
  Fn fn{[&](GRCORE_Context * ctx) {
    EXPECT_EQ(grcore_wait(ctx, w.r, 12, 4, 0, 1000000, &out), GRCORE_OK);
    return GRCORE_STEP_FINISHED;
  }};
  GRCORE_Outcome o;
  ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
  EXPECT_EQ(f.woken_at_timeout.load(), 1) << "the notify counted the waiter";
  EXPECT_EQ(out, GRCORE_WAIT_OK) << "so the waiter is told ok";
  EXPECT_EQ(grcore_region_waiters(w.r, 12), 0u);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, AStoreAndNotifyCannotFallBetweenTheCheckAndTheEnqueue) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  Forced f(GRCORE_WAIT_POINT_CHECKED);
  f.node = &c->wait_node;
  f.w = &w;
  f.offset = 28;
  GRCORE_WaitOutcome out = GRCORE_WAIT_REQUEST;
  {
    HookScope scope(f);
    Fn fn{[&](GRCORE_Context * ctx) {
      EXPECT_EQ(grcore_wait(ctx, w.r, 28, 4, 0, 500000000, &out), GRCORE_OK);
      return GRCORE_STEP_FINISHED;
    }};
    GRCORE_Outcome o;
    ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
    f.storer.join();
  }
  EXPECT_FALSE(f.stored_before_queued.load()) << "the notify ran inside the critical section";
  EXPECT_EQ(out, GRCORE_WAIT_OK) << "the notify found the waiter";
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

namespace {

/* Answers for the condition wait: `answer` for the first `times` sleeps, and
 * then the real wait. `watched`, when set, must be queued at each of those. */
struct Sleeps {
  int answer;
  int times;
  std::atomic<int> count{0};
  std::atomic<int> unqueued{0};
  const GRCORE_WaitNode * watched = nullptr;
};
Sleeps * sleeps = nullptr;

int sleep_hook(uint64_t) {
  bool early = sleeps->count.load() < sleeps->times;
  if (early && sleeps->watched != nullptr &&
      __atomic_load_n(&sleeps->watched->state, __ATOMIC_ACQUIRE) != GRCORE_WAIT_NODE_QUEUED) {
    sleeps->unqueued++;
  }
  sleeps->count++;
  return early ? sleeps->answer : 0;
}

struct SleepScope {
  explicit SleepScope(Sleeps & s) {
    sleeps = &s;
    __atomic_store_n(&grcore_cond_test_hook, &sleep_hook, __ATOMIC_RELEASE);
  }
  ~SleepScope() {
    __atomic_store_n(&grcore_cond_test_hook, static_cast<GRCORE_CondHook>(nullptr), __ATOMIC_RELEASE);
    sleeps = nullptr;
  }
};

/* Waits (bounded) until the hook has given all its early answers. */
bool answered(const Sleeps & s) {
  auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (s.count.load() < s.times) {
    if (std::chrono::steady_clock::now() > until) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

constexpr uint64_t kMs = 1000000;

} // namespace

TEST(Wait, AnEarlyEndOfTheSleepNeitherEndsTheWaitNorLosesItsPlace) {
  World w;
  GRCORE_Context * older = make(w, kAll);
  GRCORE_Context * younger = make(w, kAll);
  GRCORE_WaitOutcome first = GRCORE_WAIT_REQUEST;
  GRCORE_WaitOutcome second = GRCORE_WAIT_REQUEST;
  Sleeps early{ETIMEDOUT, 50};
  early.watched = &older->wait_node;
  SleepScope scope(early);
  Agent a(older, [&](GRCORE_Context * ctx) {
    EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, 60000 * kMs, &first), GRCORE_OK);
    return GRCORE_STEP_FINISHED;
  });
  ASSERT_TRUE(answered(early));
  EXPECT_EQ(grcore_region_waiters(w.r, 0), 1u) << "fifty timeouts too early, and still queued";
  EXPECT_EQ(early.unqueued.load(), 0);
  Agent b(younger, [&](GRCORE_Context * ctx) {
    EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, 60000 * kMs, &second), GRCORE_OK);
    return GRCORE_STEP_FINISHED;
  });
  ASSERT_TRUE(queued(w, 0, 2));
  size_t woken = 0;
  EXPECT_EQ(grcore_region_notify(w.r, 0, 1, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 1u);
  a.join();
  EXPECT_EQ(first, GRCORE_WAIT_OK) << "the older waiter is woken first";
  EXPECT_EQ(grcore_region_waiters(w.r, 0), 1u);
  EXPECT_EQ(grcore_region_notify(w.r, 0, 1, &woken), GRCORE_OK);
  EXPECT_EQ(woken, 1u);
  b.join();
  EXPECT_EQ(second, GRCORE_WAIT_OK);
  ASSERT_EQ(grcore_context_destroy(older), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(younger), GRCORE_OK);
}

TEST(Wait, ATimeoutIsAnsweredOnlyAtItsDeadlineHoweverTheSleepEnds) {
  // The sleep is said to have timed out, or to have failed, every time.
  World w;
  GRCORE_Context * c = make(w, kAll);
  GRCORE_Port * port = nullptr;
  ASSERT_EQ(grcore_context_port(c, &port), GRCORE_OK);
  for (int answer : {ETIMEDOUT, EINVAL}) {
    Sleeps ends{answer, answer == EINVAL ? INT32_MAX : 50};
    SleepScope scope(ends);
    GRCORE_WaitOutcome out = GRCORE_WAIT_REQUEST;
    GRCORE_WaitOutcome again = GRCORE_WAIT_REQUEST;
    bool woken = true;
    Fn fn{[&](GRCORE_Context * ctx) {
      auto start = std::chrono::steady_clock::now();
      EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, 60 * kMs, &out), GRCORE_OK);
      EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(60)) << answer;
      EXPECT_EQ(grcore_region_waiters(w.r, 0), 0u);
      start = std::chrono::steady_clock::now();
      EXPECT_EQ(grcore_context_wait(ctx, 60 * kMs, &woken), GRCORE_OK);
      EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(60)) << answer;
      // A wait continued after a request is a wait like any other.
      EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
      EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, 60000 * kMs, &again), GRCORE_OK);
      EXPECT_EQ(again, GRCORE_WAIT_REQUEST);
      EXPECT_EQ(grcore_context_clear_request(ctx, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
      start = std::chrono::steady_clock::now();
      EXPECT_EQ(grcore_wait_continue(ctx, 60 * kMs, &again), GRCORE_OK);
      EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(60)) << answer;
      return GRCORE_STEP_FINISHED;
    }};
    GRCORE_Outcome o;
    ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
    EXPECT_EQ(out, GRCORE_WAIT_TIMED_OUT) << answer;
    EXPECT_FALSE(woken) << answer;
    EXPECT_EQ(again, GRCORE_WAIT_TIMED_OUT) << answer;
    EXPECT_GT(ends.count.load(), 0);
    if (answer == EINVAL) {
      // 180 ms of waiting in sleeps of ten, not a spin.
      EXPECT_LE(ends.count.load(), 30) << "a failing sleep must not spin";
    }
  }
  grcore_port_release(port);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, ANotifyAndAPostEndWaitsWhoseSleepEndsEarlyOrFails) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  GRCORE_Port * port = nullptr;
  ASSERT_EQ(grcore_context_port(c, &port), GRCORE_OK);
  for (int answer : {ETIMEDOUT, EINVAL}) {
    Sleeps ends{answer, 5};
    SleepScope scope(ends);
    GRCORE_WaitOutcome out = GRCORE_WAIT_REQUEST;
    bool woken = false;
    for (bool on_word : {true, false}) {
      ends.count = 0;
      Agent a(c, [&](GRCORE_Context * ctx) {
        // With no limit of its own too: a failing wait must not spin there.
        if (on_word) {
          EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, GRCORE_UNLIMITED, &out), GRCORE_OK);
        } else {
          EXPECT_EQ(grcore_context_wait(ctx, 60000 * kMs, &woken), GRCORE_OK);
          EXPECT_EQ(grcore_context_clear_request(ctx, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
        }
        return GRCORE_STEP_FINISHED;
      });
      EXPECT_TRUE(answered(ends));
      if (on_word) {
        size_t n = 0;
        EXPECT_EQ(grcore_region_notify(w.r, 0, 1, &n), GRCORE_OK);
        EXPECT_EQ(n, 1u) << answer;
      } else {
        EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
      }
      a.join();
    }
    EXPECT_EQ(out, GRCORE_WAIT_OK) << answer;
    EXPECT_TRUE(woken) << answer;
  }
  grcore_port_release(port);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

TEST(Wait, PingPongLosesNoWakeup) {
  // Two agents hand a turn back and forth through one word: each waits while
  // the turn is the other's and notifies after passing it. A lost wakeup
  // would leave one waiting out its (long) timeout.
  World w;
  constexpr uint32_t kRounds = 2000;
  GRCORE_Context * a = make(w, kAll);
  GRCORE_Context * b = make(w, kAll);
  std::atomic<int> timeouts{0};
  auto player = [&](uint32_t me) {
    return [&, me](GRCORE_Context * ctx) {
      for (uint32_t i = 0; i < kRounds; i++) {
        for (;;) {
          uint32_t turn = grcore_shared_atomic_load_u32(w.word(40));
          if (turn % 2 == me) {
            break;
          }
          GRCORE_WaitOutcome out;
          EXPECT_EQ(grcore_wait(ctx, w.r, 40, 4, turn, UINT64_C(5000000000), &out), GRCORE_OK);
          if (out == GRCORE_WAIT_TIMED_OUT) {
            timeouts++;
          }
        }
        grcore_shared_atomic_add_u32(w.word(40), 1);
        size_t woken = 0;
        EXPECT_EQ(grcore_wait_notify(ctx, w.r, 40, 1, &woken), GRCORE_OK);
      }
      return GRCORE_STEP_FINISHED;
    };
  };
  Agent pa(a, player(0));
  Agent pb(b, player(1));
  pa.join();
  pb.join();
  EXPECT_EQ(timeouts.load(), 0);
  EXPECT_EQ(grcore_shared_atomic_load_u32(w.word(40)), 2 * kRounds);
  ASSERT_EQ(grcore_context_destroy(a), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(b), GRCORE_OK);
}

TEST(Wait, AsynchronousPingPongLosesNoWakeup) {
  // The same hand-off, with one side waiting asynchronously and parking until
  // its kind arrives, as an engine's event loop would.
  World w;
  constexpr uint32_t kRounds = 1000;
  GRCORE_Context * a = make(w, kAll);
  GRCORE_Context * b = make(w, kAll);
  std::atomic<int> stuck{0};
  Agent pa(a, [&](GRCORE_Context * ctx) {
    for (uint32_t i = 0; i < kRounds; i++) {
      for (;;) {
        uint32_t turn = grcore_shared_atomic_load_u32(w.word(48));
        if (turn % 2 == 0) {
          break;
        }
        GRCORE_WaitOutcome out;
        uint64_t tok = 0;
        EXPECT_EQ(grcore_wait_async(ctx, w.r, 48, 4, turn, GRCORE_REQUEST_INTERRUPT, &out, &tok), GRCORE_OK);
        if (out == GRCORE_WAIT_NOT_EQUAL) {
          continue;
        }
        bool woken = false;
        EXPECT_EQ(grcore_context_wait(ctx, UINT64_C(5000000000), &woken), GRCORE_OK);
        if (!woken) {
          stuck++;
        }
        EXPECT_EQ(grcore_context_clear_request(ctx, GRCORE_REQUEST_INTERRUPT), GRCORE_OK);
        uint64_t got = 0;
        EXPECT_TRUE(grcore_wait_async_take(ctx, &got));
        EXPECT_EQ(got, tok);
      }
      grcore_shared_atomic_add_u32(w.word(48), 1);
      size_t woken = 0;
      EXPECT_EQ(grcore_wait_notify(ctx, w.r, 48, 1, &woken), GRCORE_OK);
    }
    return GRCORE_STEP_FINISHED;
  });
  Agent pb(b, [&](GRCORE_Context * ctx) {
    for (uint32_t i = 0; i < kRounds; i++) {
      for (;;) {
        uint32_t turn = grcore_shared_atomic_load_u32(w.word(48));
        if (turn % 2 == 1) {
          break;
        }
        GRCORE_WaitOutcome out;
        EXPECT_EQ(grcore_wait(ctx, w.r, 48, 4, turn, UINT64_C(5000000000), &out), GRCORE_OK);
        if (out == GRCORE_WAIT_TIMED_OUT) {
          stuck++;
        }
      }
      grcore_shared_atomic_add_u32(w.word(48), 1);
      size_t woken = 0;
      EXPECT_EQ(grcore_wait_notify(ctx, w.r, 48, 1, &woken), GRCORE_OK);
    }
    return GRCORE_STEP_FINISHED;
  });
  pa.join();
  pb.join();
  EXPECT_EQ(stuck.load(), 0);
  EXPECT_EQ(grcore_shared_atomic_load_u32(w.word(48)), 2 * kRounds);
  ASSERT_EQ(grcore_context_destroy(a), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(b), GRCORE_OK);
}

namespace {

/* A deterministic guest that waits, times out, and resolves an asynchronous
 * wait it notifies itself; it returns what each call answered. */
/**
 * The timeout the recording waits out. A replay must answer from the log, so it
 * takes less than this; long enough that a replay's own cost, under Valgrind
 * too, is nowhere near it.
 */
constexpr uint64_t kDeterministicTimeoutNs = 500000000;

std::vector<uint64_t> deterministic_guest(World & w, GRCORE_Context * ctx, bool vary) {
  std::vector<uint64_t> seen;
  GRCORE_WaitOutcome out;
  EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 1, GRCORE_UNLIMITED, &out), GRCORE_OK);
  seen.push_back(out); // not equal
  EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, kDeterministicTimeoutNs, &out), GRCORE_OK);
  seen.push_back(out); // timed out
  uint64_t tok = 0;
  EXPECT_EQ(grcore_wait_async(ctx, w.r, 8, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &tok), GRCORE_OK);
  seen.push_back(out);
  seen.push_back(tok);
  size_t woken = 0;
  if (vary) {
    // Where the log has a notify, the guest waits.
    GRCORE_Result r = grcore_wait(ctx, w.r, 8, 4, 0, 0, &out);
    seen.push_back(static_cast<uint64_t>(r));
    return seen;
  }
  EXPECT_EQ(grcore_wait_notify(ctx, w.r, 8, 1, &woken), GRCORE_OK);
  seen.push_back(woken);
  uint64_t got = 0;
  seen.push_back(grcore_wait_async_take(ctx, &got));
  seen.push_back(got);
  return seen;
}

} // namespace

TEST(Wait, ADeterministicContextsWaitsReplayWithoutBlocking) {
  std::vector<unsigned char> log;
  std::vector<uint64_t> recorded;
  {
    World w;
    GRCORE_Context * c = make(w, GRCORE_CAPABILITY_BLOCK, true);
    GRCORE_Recorder * rec = nullptr;
    ASSERT_EQ(grcore_recorder_create(nullptr, nullptr, &rec), GRCORE_OK);
    ASSERT_EQ(grcore_recorder_set_identity(rec, "wait-test", nullptr, 0), GRCORE_OK);
    ASSERT_EQ(grcore_context_record(c, rec), GRCORE_OK);
    Fn fn{[&](GRCORE_Context * ctx) {
      recorded = deterministic_guest(w, ctx, false);
      return GRCORE_STEP_FINISHED;
    }};
    GRCORE_Outcome o;
    ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
    const void * b = nullptr;
    size_t n = 0;
    ASSERT_EQ(grcore_recorder_bytes(rec, &b, &n), GRCORE_OK);
    log.assign(static_cast<const unsigned char *>(b), static_cast<const unsigned char *>(b) + n);
    ASSERT_EQ(grcore_context_recorder_detach(c), GRCORE_OK);
    grcore_recorder_destroy(rec);
    ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  }
  ASSERT_EQ(recorded.size(), 7u);
  EXPECT_EQ(recorded[0], GRCORE_WAIT_NOT_EQUAL);
  EXPECT_EQ(recorded[1], GRCORE_WAIT_TIMED_OUT);
  EXPECT_EQ(recorded[4], 1u);
  EXPECT_EQ(recorded[5], 1u);
  {
    World w;
    // The word now differs: a replay answers from the log, not the memory.
    w.store(0, 1);
    GRCORE_Context * c = make(w, GRCORE_CAPABILITY_BLOCK, true);
    ASSERT_EQ(grcore_context_replay(c, log.data(), log.size(), nullptr, "wait-test", nullptr, 0, nullptr),
        GRCORE_OK);
    std::vector<uint64_t> replayed;
    std::chrono::steady_clock::duration took{};
    Fn fn{[&](GRCORE_Context * ctx) {
      auto start = std::chrono::steady_clock::now();
      replayed = deterministic_guest(w, ctx, false);
      took = std::chrono::steady_clock::now() - start;
      return GRCORE_STEP_FINISHED;
    }};
    GRCORE_Outcome o;
    ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
    EXPECT_EQ(replayed, recorded);
    EXPECT_LT(took, std::chrono::nanoseconds(kDeterministicTimeoutNs)) << "the timeout was not waited out again";
    EXPECT_EQ(grcore_region_waiters(w.r, 8), 0u) << "nothing queued in a replay";
    EXPECT_EQ(grcore_replay_finish(c), GRCORE_OK);
    ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  }
  {
    World w;
    GRCORE_Context * c = make(w, GRCORE_CAPABILITY_BLOCK, true);
    ASSERT_EQ(grcore_context_replay(c, log.data(), log.size(), nullptr, "wait-test", nullptr, 0, nullptr),
        GRCORE_OK);
    std::vector<uint64_t> replayed;
    Fn fn{[&](GRCORE_Context * ctx) {
      replayed = deterministic_guest(w, ctx, true);
      return GRCORE_STEP_FINISHED;
    }};
    GRCORE_Outcome o;
    (void)grcore_run(c, fn_entry, &fn, &o);
    EXPECT_EQ(replayed.back(), static_cast<uint64_t>(GRCORE_ERR_CORRUPT));
    const char * what = nullptr;
    ASSERT_TRUE(grcore_replay_divergence(c, &what));
    EXPECT_STREQ(what, "a wait operation was answered where the log has another");
    ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  }
}

namespace {

struct Taken {
  uint64_t token;
  bool own;
  bool operator==(const Taken & o) const { return token == o.token && own == o.own; }
};

uint64_t wait_async(World & w, GRCORE_Context * ctx, size_t offset) {
  GRCORE_WaitOutcome out;
  uint64_t token = 0;
  EXPECT_EQ(grcore_wait_async(ctx, w.r, offset, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &token), GRCORE_OK);
  EXPECT_EQ(out, GRCORE_WAIT_OK);
  return token;
}

size_t wait_notify(World & w, GRCORE_Context * ctx, size_t offset, size_t count) {
  size_t woken = 0;
  EXPECT_EQ(grcore_wait_notify(ctx, w.r, offset, count, &woken), GRCORE_OK);
  return woken;
}

std::vector<Taken> take_all(GRCORE_Context * ctx) {
  std::vector<Taken> all;
  Taken t{};
  while (grcore_wait_async_take_from(ctx, &t.token, &t.own)) {
    all.push_back(t);
  }
  return all;
}

} // namespace

TEST(Wait, ATakeSaysWhetherItsOwnContextNotifiedIt) {
  World w;
  GRCORE_Context * a = make(w, kAll);
  GRCORE_Context * b = make(w, kAll);
  auto as_b = [&](std::function<void(GRCORE_Context *)> body) {
    Fn fn{[&](GRCORE_Context * ctx) {
      body(ctx);
      return GRCORE_STEP_FINISHED;
    }};
    GRCORE_Outcome o;
    EXPECT_EQ(grcore_run(b, fn_entry, &fn, &o), GRCORE_OK);
  };
  Fn fn{[&](GRCORE_Context * ctx) {
    // The queue is a1, b1, a2. The other context takes a1; then this one
    // takes b1 and a2, and must not claim a1 with them.
    uint64_t a1 = wait_async(w, ctx, 0);
    uint64_t b1 = 0;
    as_b([&](GRCORE_Context * other) { b1 = wait_async(w, other, 0); });
    uint64_t a2 = wait_async(w, ctx, 0);
    as_b([&](GRCORE_Context * other) { EXPECT_EQ(wait_notify(w, other, 0, 1), 1u); });
    EXPECT_EQ(wait_notify(w, ctx, 0, 2), 2u);
    EXPECT_EQ(take_all(ctx), (std::vector<Taken>{{a1, false}, {a2, true}}));
    as_b([&](GRCORE_Context * other) {
      EXPECT_EQ(take_all(other), (std::vector<Taken>{{b1, false}})) << "a's notify, not b's own";
    });
    // A host's notify is nobody's own, though it runs on this thread.
    uint64_t a3 = wait_async(w, ctx, 0);
    size_t woken = 0;
    EXPECT_EQ(grcore_region_notify(w.r, 0, 1, &woken), GRCORE_OK);
    EXPECT_EQ(woken, 1u);
    // The older take gives the same order, and drops the flag.
    uint64_t a4 = wait_async(w, ctx, 0);
    uint64_t a5 = wait_async(w, ctx, 0);
    EXPECT_EQ(wait_notify(w, ctx, 0, 2), 2u);
    Taken t{};
    EXPECT_TRUE(grcore_wait_async_take_from(ctx, &t.token, &t.own));
    EXPECT_EQ(t, (Taken{a3, false}));
    EXPECT_TRUE(grcore_wait_async_take(ctx, &t.token));
    EXPECT_EQ(t.token, a4);
    // A refusal writes nothing, and takes nothing.
    t = {99, true};
    EXPECT_FALSE(grcore_wait_async_take_from(ctx, nullptr, &t.own));
    EXPECT_FALSE(grcore_wait_async_take_from(ctx, &t.token, nullptr));
    EXPECT_FALSE(grcore_wait_async_take_from(nullptr, &t.token, &t.own));
    EXPECT_FALSE(grcore_wait_async_take_from(b, &t.token, &t.own)) << "not running";
    EXPECT_EQ(t, (Taken{99, true}));
    EXPECT_EQ(take_all(ctx), (std::vector<Taken>{{a5, true}}));
    EXPECT_FALSE(grcore_wait_async_take_from(ctx, &t.token, &t.own));
    EXPECT_EQ(t, (Taken{99, true})) << "nothing resolved";
    return GRCORE_STEP_FINISHED;
  }};
  GRCORE_Outcome o;
  ASSERT_EQ(grcore_run(a, fn_entry, &fn, &o), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(a), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(b), GRCORE_OK);
}

TEST(Wait, WhoNotifiedATokenIsRecordedAndReplayed) {
  std::vector<unsigned char> log;
  std::vector<Taken> recorded;
  for (bool replay : {false, true}) {
    World w;
    GRCORE_Context * c = make(w, GRCORE_CAPABILITY_BLOCK, true);
    GRCORE_Recorder * rec = nullptr;
    if (replay) {
      ASSERT_EQ(grcore_context_replay(c, log.data(), log.size(), nullptr, "wait-own", nullptr, 0, nullptr),
          GRCORE_OK);
    } else {
      ASSERT_EQ(grcore_recorder_create(nullptr, nullptr, &rec), GRCORE_OK);
      ASSERT_EQ(grcore_recorder_set_identity(rec, "wait-own", nullptr, 0), GRCORE_OK);
      ASSERT_EQ(grcore_context_record(c, rec), GRCORE_OK);
    }
    std::vector<Taken> seen;
    Fn fn{[&](GRCORE_Context * ctx) {
      uint64_t first = wait_async(w, ctx, 0);
      uint64_t second = wait_async(w, ctx, 0);
      if (!replay) { // the host, which a replay does not have
        EXPECT_EQ(grcore_region_notify(w.r, 0, 1, nullptr), GRCORE_OK);
      }
      EXPECT_EQ(wait_notify(w, ctx, 0, 5), 1u);
      seen = take_all(ctx);
      EXPECT_EQ(seen, (std::vector<Taken>{{first, false}, {second, true}})) << "replay " << replay;
      return GRCORE_STEP_FINISHED;
    }};
    GRCORE_Outcome o;
    ASSERT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
    if (replay) {
      EXPECT_EQ(seen, recorded);
      EXPECT_EQ(grcore_replay_finish(c), GRCORE_OK);
    } else {
      recorded = seen;
      const void * b = nullptr;
      size_t n = 0;
      ASSERT_EQ(grcore_recorder_bytes(rec, &b, &n), GRCORE_OK);
      log.assign(static_cast<const unsigned char *>(b), static_cast<const unsigned char *>(b) + n);
      ASSERT_EQ(grcore_context_recorder_detach(c), GRCORE_OK);
      grcore_recorder_destroy(rec);
    }
    ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  }
}

namespace {

std::atomic<uint64_t> visited{0};

void visit_hook(GRCORE_WaitPoint point, const GRCORE_WaitNode *) {
  if (point == GRCORE_WAIT_POINT_VISITED) {
    visited.fetch_add(1, std::memory_order_relaxed);
  }
}

struct VisitScope {
  VisitScope() {
    visited = 0;
    __atomic_store_n(&grcore_wait_test_hook, &visit_hook, __ATOMIC_RELEASE);
  }
  ~VisitScope() {
    __atomic_store_n(&grcore_wait_test_hook, static_cast<GRCORE_WaitHook>(nullptr), __ATOMIC_RELEASE);
  }
};

constexpr uint64_t kMany = 100000;

/* Runs `body` in a context that has a region of a word for each of kMany. */
void with_many(std::function<void(GRCORE_Context *, GRCORE_Region *)> body) {
  World w;
  GRCORE_Context * c = make(w, kAll);
  GRCORE_Region * big = nullptr;
  ASSERT_EQ(grcore_region_create(w.g, 4 * kMany + 64, 4 * kMany + 64, &big), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(c, big), GRCORE_OK);
  Fn fn{[&](GRCORE_Context * ctx) {
    VisitScope scope;
    body(ctx, big);
    return GRCORE_STEP_FINISHED;
  }};
  GRCORE_Outcome o;
  EXPECT_EQ(grcore_run(c, fn_entry, &fn, &o), GRCORE_OK);
  EXPECT_EQ(grcore_context_destroy(c), GRCORE_OK);
  grcore_region_release(big);
}

} // namespace

/* Each stops once it has looked at too many nodes: at the cost these tests
 * exist to refuse, finishing would take hours. */

TEST(Wait, ANotifyDoesNotPayForWaitersAtOtherOffsets) {
  with_many([](GRCORE_Context * ctx, GRCORE_Region * big) {
    GRCORE_WaitOutcome out;
    uint64_t token = 0;
    for (uint64_t i = 0; i < kMany; i++) {
      ASSERT_EQ(grcore_wait_async(ctx, big, 8, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &token), GRCORE_OK);
    }
    ASSERT_EQ(grcore_region_waiters(big, 8), kMany);
    visited = 0;
    for (uint64_t i = 0; i < kMany && visited.load() <= 2 * kMany; i++) {
      size_t woken = 1;
      ASSERT_EQ(grcore_wait_notify(ctx, big, 12, GRCORE_NOTIFY_ALL, &woken), GRCORE_OK);
      ASSERT_EQ(woken, 0u);
    }
    EXPECT_GE(visited.load(), kMany) << "the count is of something";
    EXPECT_LE(visited.load(), 2 * kMany);
    // Nor for the younger waiters at its own.
    visited = 0;
    for (uint64_t i = 0; i < kMany && visited.load() <= 3 * kMany; i++) {
      size_t woken = 0;
      ASSERT_EQ(grcore_wait_notify(ctx, big, 8, 1, &woken), GRCORE_OK);
      ASSERT_EQ(woken, 1u);
    }
    EXPECT_LE(visited.load(), 3 * kMany);
  });
}

TEST(Wait, ANotifyAmongWaitersAtManyOffsetsTakesFewSteps) {
  with_many([](GRCORE_Context * ctx, GRCORE_Region * big) {
    GRCORE_WaitOutcome out;
    uint64_t token = 0;
    const uint64_t limit = 64 * kMany;
    for (uint64_t i = 0; i < kMany; i++) {
      ASSERT_EQ(grcore_wait_async(ctx, big, 4 * i, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &token), GRCORE_OK);
      ASSERT_LE(visited.load(), limit);
    }
    visited = 0;
    for (uint64_t i = 0; i < kMany && visited.load() <= limit; i++) {
      size_t woken = 0;
      ASSERT_EQ(grcore_wait_notify(ctx, big, 4 * i, 1, &woken), GRCORE_OK);
      ASSERT_EQ(woken, 1u);
      ASSERT_EQ(grcore_wait_notify(ctx, big, 4 * i, 1, &woken), GRCORE_OK);
      ASSERT_EQ(woken, 0u);
    }
    EXPECT_LE(visited.load(), limit);
  });
}

TEST(Wait, ACancelFindsItsTokenWithoutAWalk) {
  // Oldest first, as timeouts come, and newest first.
  for (bool oldest_first : {true, false}) {
    with_many([&](GRCORE_Context * ctx, GRCORE_Region * big) {
      GRCORE_WaitOutcome out;
      std::vector<uint64_t> tokens(kMany);
      const uint64_t limit = 64 * kMany;
      for (uint64_t i = 0; i < kMany; i++) {
        ASSERT_EQ(grcore_wait_async(ctx, big, 8, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &tokens[i]), GRCORE_OK);
        ASSERT_LE(visited.load(), limit);
      }
      visited = 0;
      for (uint64_t i = 0; i < kMany && visited.load() <= limit; i++) {
        bool notified = true;
        uint64_t token = tokens[oldest_first ? i : kMany - 1 - i];
        ASSERT_EQ(grcore_wait_async_cancel(ctx, token, &notified), GRCORE_OK);
        ASSERT_FALSE(notified);
      }
      EXPECT_GE(visited.load(), kMany) << "the count is of something";
      EXPECT_LE(visited.load(), limit);
      EXPECT_EQ(grcore_region_waiters(big, 8), 0u);
    });
  }
}

TEST(Wait, AnyMixOfQueuesCancelsAndNotifiesMatchesAModel) {
  // The model is a queue for each offset, and the order of notification.
  struct Waiting {
    size_t offset;
    bool notified;
  };
  for (uint32_t seed = 1; seed <= 8; seed++) {
    with_many([&](GRCORE_Context * ctx, GRCORE_Region * big) {
      std::mt19937 rng(seed);
      std::map<size_t, std::deque<uint64_t>> queues;
      std::map<uint64_t, Waiting> waits;
      std::deque<uint64_t> resolved;
      // Neighbouring words, and words that share many low bits.
      auto any_offset = [&]() -> size_t {
        return rng() % 2 ? 4 * (rng() % 24) : 4096 * (rng() % 24);
      };
      for (int step = 0; step < 6000; step++) {
        size_t offset = any_offset();
        switch (rng() % 8) {
        case 0:
        case 1:
        case 2:
        case 3: { // queue
          GRCORE_WaitOutcome out;
          uint64_t token = 0;
          ASSERT_EQ(grcore_wait_async(ctx, big, offset, 4, 0, GRCORE_REQUEST_INTERRUPT, &out, &token), GRCORE_OK);
          queues[offset].push_back(token);
          waits[token] = {offset, false};
          break;
        }
        case 4:
        case 5: { // cancel one, or a token that is not there
          auto it = waits.lower_bound(waits.empty() ? 1 : rng() % (waits.rbegin()->first + 2));
          uint64_t token = it == waits.end() ? UINT64_MAX - rng() % 8 : it->first;
          bool notified = false;
          GRCORE_Result r = grcore_wait_async_cancel(ctx, token, &notified);
          if (it == waits.end()) {
            ASSERT_EQ(r, GRCORE_ERR_INVALID);
            break;
          }
          ASSERT_EQ(r, GRCORE_OK);
          ASSERT_EQ(notified, it->second.notified);
          if (!notified) {
            auto & q = queues[it->second.offset];
            q.erase(std::find(q.begin(), q.end(), token));
            waits.erase(it);
          }
          break;
        }
        case 6: { // notify some
          size_t count = rng() % 4;
          auto & q = queues[offset];
          size_t expected = std::min(count, q.size());
          size_t woken = 99;
          ASSERT_EQ(grcore_wait_notify(ctx, big, offset, count, &woken), GRCORE_OK);
          ASSERT_EQ(woken, expected);
          for (size_t i = 0; i < expected; i++) {
            waits[q.front()].notified = true;
            resolved.push_back(q.front());
            q.pop_front();
          }
          ASSERT_EQ(grcore_wait_notify(ctx, big, offset + 1, GRCORE_NOTIFY_ALL, &woken), GRCORE_OK);
          ASSERT_EQ(woken, 0u) << "no word starts there";
          break;
        }
        default: { // take one
          uint64_t token = 0;
          ASSERT_EQ(grcore_wait_async_take(ctx, &token), !resolved.empty());
          if (!resolved.empty()) {
            ASSERT_EQ(token, resolved.front());
            waits.erase(token);
            resolved.pop_front();
          }
          break;
        }
        }
        ASSERT_EQ(grcore_region_waiters(big, offset), queues[offset].size());
      }
      // What is left goes with the context.
    });
  }
}

/* ---- A follower that is blocked (b/request.h) --------------------------- */

namespace {

/* What a thread is doing, and whether it finished within `limit`. */
bool within(const std::atomic<bool> & done, std::chrono::milliseconds limit) {
  auto until = std::chrono::steady_clock::now() + limit;
  while (!done.load()) {
    if (std::chrono::steady_clock::now() > until) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

enum class Stop { kPort, kOwner, kResolved };

} // namespace

TEST(Wait, StoppingALeaderWakesAFollowerBlockedWithNoTimeout) {
  for (Stop how : {Stop::kPort, Stop::kOwner, Stop::kResolved}) {
    for (bool on_word : {true, false}) {
      World w;
      GRCORE_Context * leader = make(w, kAll);
      GRCORE_Context * follower = make(w, kAll);
      ASSERT_EQ(grcore_context_follow(follower, leader), GRCORE_OK);
      GRCORE_Port * port = nullptr;
      GRCORE_Port * own = nullptr;
      ASSERT_EQ(grcore_context_port(leader, &port), GRCORE_OK);
      ASSERT_EQ(grcore_context_port(follower, &own), GRCORE_OK);
      Sleeps asleep{0, 0};
      SleepScope scope(asleep);
      std::atomic<bool> done{false};
      GRCORE_Verdict verdict = GRCORE_VERDICT_CONTINUE;
      Agent a(follower, [&](GRCORE_Context * ctx) {
        if (on_word) {
          GRCORE_WaitOutcome out = GRCORE_WAIT_OK;
          EXPECT_EQ(grcore_wait(ctx, w.r, 0, 4, 0, GRCORE_UNLIMITED, &out), GRCORE_OK);
          EXPECT_EQ(out, GRCORE_WAIT_REQUEST);
        } else {
          bool woken = false;
          EXPECT_EQ(grcore_context_wait(ctx, GRCORE_UNLIMITED, &woken), GRCORE_OK);
          EXPECT_TRUE(woken);
        }
        done = true;
        verdict = GRCORE_POLL(ctx);
        return verdict == GRCORE_VERDICT_UNWIND ? GRCORE_STEP_UNWOUND : GRCORE_STEP_FINISHED;
      });
      while (asleep.count.load() == 0) { // the hook runs under the port's mutex
        std::this_thread::yield();
      }
      switch (how) {
      case Stop::kPort:
        EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_TERMINATE), GRCORE_OK);
        break;
      case Stop::kOwner:
        EXPECT_EQ(grcore_context_terminate(leader), GRCORE_OK);
        break;
      case Stop::kResolved: {
        // The leader's asynchronous wait posts a terminate when it is notified.
        Fn fn{[&](GRCORE_Context * ctx) {
          GRCORE_WaitOutcome out;
          uint64_t token = 0;
          EXPECT_EQ(grcore_wait_async(ctx, w.r, 8, 4, 0, GRCORE_REQUEST_TERMINATE, &out, &token), GRCORE_OK);
          return GRCORE_STEP_FINISHED;
        }};
        GRCORE_Outcome o;
        EXPECT_EQ(grcore_run(leader, fn_entry, &fn, &o), GRCORE_OK);
        size_t woken = 0;
        EXPECT_EQ(grcore_region_notify(w.r, 8, 1, &woken), GRCORE_OK);
        EXPECT_EQ(woken, 1u);
        break;
      }
      }
      EXPECT_TRUE(within(done, std::chrono::seconds(5)))
          << "how " << static_cast<int>(how) << ", on a word " << on_word;
      // Whatever happened, the follower does not stay asleep.
      EXPECT_EQ(grcore_port_post(own, GRCORE_REQUEST_TERMINATE), GRCORE_OK);
      a.join();
      EXPECT_EQ(verdict, GRCORE_VERDICT_UNWIND);
      grcore_port_release(port);
      grcore_port_release(own);
      ASSERT_EQ(grcore_context_destroy(follower), GRCORE_OK);
      ASSERT_EQ(grcore_context_destroy(leader), GRCORE_OK);
    }
  }
}

namespace {

/* Between a follower's test of its request word and its sleep, with its port's
 * mutex held: the leader is stopped from another thread, and given time. */
struct BetweenTestAndSleep {
  GRCORE_Port * leader = nullptr;
  std::thread poster;
  std::atomic<bool> posted{false};
  bool posted_before_sleep = false;
};
BetweenTestAndSleep * between = nullptr;

int between_hook(uint64_t) {
  if (!between->poster.joinable()) {
    between->poster = std::thread([] {
      EXPECT_EQ(grcore_port_post(between->leader, GRCORE_REQUEST_TERMINATE), GRCORE_OK);
      between->posted = true;
    });
    between->posted_before_sleep = within(between->posted, std::chrono::milliseconds(200));
  }
  return 0;
}

} // namespace

TEST(Wait, AStopOfTheLeaderCannotFallBetweenAFollowersTestAndItsSleep) {
  World w;
  GRCORE_Context * leader = make(w, kAll);
  GRCORE_Context * follower = make(w, kAll);
  ASSERT_EQ(grcore_context_follow(follower, leader), GRCORE_OK);
  BetweenTestAndSleep b;
  ASSERT_EQ(grcore_context_port(leader, &b.leader), GRCORE_OK);
  between = &b;
  __atomic_store_n(&grcore_cond_test_hook, &between_hook, __ATOMIC_RELEASE);
  Fn fn{[&](GRCORE_Context * ctx) {
    bool woken = false;
    auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(grcore_context_wait(ctx, 6000 * kMs, &woken), GRCORE_OK);
    EXPECT_TRUE(woken);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5))
        << "the signal was lost, and only the timeout ended the wait";
    return GRCORE_STEP_FINISHED;
  }};
  GRCORE_Outcome o;
  EXPECT_EQ(grcore_run(follower, fn_entry, &fn, &o), GRCORE_OK);
  __atomic_store_n(&grcore_cond_test_hook, static_cast<GRCORE_CondHook>(nullptr), __ATOMIC_RELEASE);
  ASSERT_TRUE(b.poster.joinable());
  b.poster.join();
  between = nullptr;
  EXPECT_FALSE(b.posted_before_sleep) << "the post signalled without the follower's mutex";
  grcore_port_release(b.leader);
  ASSERT_EQ(grcore_context_destroy(follower), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(leader), GRCORE_OK);
}

TEST(Wait, ContextsThatFollowEachOtherAreStoppedFromTwoThreads) {
  World w;
  GRCORE_Context * a = make(w, kAll);
  GRCORE_Context * b = make(w, kAll);
  ASSERT_EQ(grcore_context_follow(a, b), GRCORE_OK);
  ASSERT_EQ(grcore_context_follow(b, a), GRCORE_OK);
  GRCORE_Port * ports[2] = {nullptr, nullptr};
  ASSERT_EQ(grcore_context_port(a, &ports[0]), GRCORE_OK);
  ASSERT_EQ(grcore_context_port(b, &ports[1]), GRCORE_OK);
  std::thread posters[2];
  for (int i = 0; i < 2; i++) {
    posters[i] = std::thread([&, i] {
      for (int n = 0; n < 5000; n++) {
        EXPECT_EQ(grcore_port_post(ports[i], GRCORE_REQUEST_TIME), GRCORE_OK);
      }
    });
  }
  for (auto & t : posters) {
    t.join();
  }
  EXPECT_TRUE(grcore_context_request_pending(a, GRCORE_REQUEST_TIME));
  EXPECT_TRUE(grcore_context_request_pending(b, GRCORE_REQUEST_TIME));
  grcore_port_release(ports[0]);
  grcore_port_release(ports[1]);
  ASSERT_EQ(grcore_context_destroy(a), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(b), GRCORE_OK);
}

TEST(Wait, FollowersComeAndGoWhileTheirLeaderIsStopped) {
  // The post reads each follower's port, which the follower's thread makes
  // and lets go. A race here is ThreadSanitizer's to see.
  World w;
  GRCORE_Context * leader = make(w, kAll);
  GRCORE_Port * port = nullptr;
  ASSERT_EQ(grcore_context_port(leader, &port), GRCORE_OK);
  std::atomic<bool> stop{false};
  std::thread poster([&] {
    while (!stop.load()) {
      EXPECT_EQ(grcore_port_post(port, GRCORE_REQUEST_TIME), GRCORE_OK);
      std::this_thread::yield();
    }
  });
  for (int i = 0; i < 300; i++) {
    GRCORE_Context * f = make(w, kAll);
    EXPECT_EQ(grcore_context_follow(f, leader), GRCORE_OK);
    Fn fn{[&](GRCORE_Context * ctx) {
      bool woken = false; // makes the port, and the leader's post ends it
      EXPECT_EQ(grcore_context_wait(ctx, 60000 * kMs, &woken), GRCORE_OK);
      EXPECT_TRUE(woken);
      return GRCORE_STEP_FINISHED;
    }};
    GRCORE_Outcome o;
    EXPECT_EQ(grcore_run(f, fn_entry, &fn, &o), GRCORE_OK);
    EXPECT_EQ(grcore_context_destroy(f), GRCORE_OK);
  }
  stop = true;
  poster.join();
  grcore_port_release(port);
  ASSERT_EQ(grcore_context_destroy(leader), GRCORE_OK);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

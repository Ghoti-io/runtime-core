/**
 * @file
 *
 * The group's meter as a payer of its own: its limit, the charge and release
 * entry for bytes a host library holds for several contexts, and its use from
 * threads that own no context.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/b/region.h>

#include <atomic>
#include <thread>
#include <vector>

namespace {

struct Group {
  GRCORE_Group * g = nullptr;
  Group(const GRCORE_Allocator * a = nullptr,
      const GRCORE_PageProvider * p = nullptr) {
    EXPECT_EQ(grcore_group_create(a, p, &g), GRCORE_OK);
  }
  ~Group() {
    EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
  }
  Group(const Group &) = delete;
  Group & operator=(const Group &) = delete;
};

} // namespace

TEST(GroupMeter, NullArgumentsAreRefusedOrReadAsNothing) {
  EXPECT_EQ(grcore_group_charge(nullptr, 1), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_release(nullptr, 0), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_set_memory_limit(nullptr, 1), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_memory_limit(nullptr), GRCORE_UNLIMITED);
  EXPECT_EQ(grcore_group_memory_charged(nullptr), 0u);
  EXPECT_EQ(grcore_group_memory_refusals(nullptr), 0u);
}

TEST(GroupMeter, AChargeIsOnTheGroupOnceAndOnNoContext) {
  Group w;
  GRCORE_Context *a, *b;
  ASSERT_EQ(grcore_context_create(w.g, nullptr, &a), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(w.g, nullptr, &b), GRCORE_OK);
  uint64_t in_a = grcore_context_memory_in_use(a);
  uint64_t in_b = grcore_context_memory_in_use(b);
  uint64_t start = grcore_group_memory_in_use(w.g);
  uint64_t blocks = grcore_group_memory_blocks(w.g);
  // A module both contexts use: charged once, by whoever holds it.
  ASSERT_EQ(grcore_group_charge(w.g, 40000), GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), start + 40000);
  EXPECT_EQ(grcore_group_memory_charged(w.g), 40000u);
  EXPECT_EQ(grcore_group_memory_peak(w.g), start + 40000);
  EXPECT_EQ(grcore_group_memory_blocks(w.g), blocks); // bytes, not a block
  EXPECT_EQ(grcore_context_memory_in_use(a), in_a);
  EXPECT_EQ(grcore_context_memory_in_use(b), in_b);
  EXPECT_EQ(grcore_group_charge(w.g, 0), GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_charged(w.g), 40000u);
  ASSERT_EQ(grcore_group_release(w.g, 30000), GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_charged(w.g), 10000u);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), start + 10000);
  ASSERT_EQ(grcore_group_release(w.g, 10000), GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), start);
  EXPECT_EQ(grcore_group_memory_peak(w.g), start + 40000);
  EXPECT_EQ(grcore_context_destroy(a), GRCORE_OK);
  EXPECT_EQ(grcore_context_destroy(b), GRCORE_OK);
}

TEST(GroupMeter, ReleasingMoreThanIsChargedIsRefusedAndChangesNothing) {
  Group w;
  const GRCORE_Allocator * al = grcore_group_allocator(w.g);
  void * p = al->malloc_fn(al->ctx, 500); // on the meter, but not a charge
  ASSERT_NE(p, nullptr);
  ASSERT_EQ(grcore_group_charge(w.g, 100), GRCORE_OK);
  EXPECT_EQ(grcore_group_release(w.g, 101), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_memory_charged(w.g), 100u);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), 600u);
  EXPECT_EQ(grcore_group_release(w.g, 100), GRCORE_OK);
  EXPECT_EQ(grcore_group_release(w.g, 1), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_release(w.g, 0), GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), 500u);
  al->free_fn(al->ctx, p);
}

TEST(GroupMeter, DestroyIsRefusedWhileBytesAreCharged) {
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  ASSERT_EQ(grcore_group_charge(g, 7), GRCORE_OK);
  // ASSERT: a destroy that wrongly succeeds leaves `g` freed.
  ASSERT_EQ(grcore_group_destroy(g), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_memory_charged(g), 7u);
  ASSERT_EQ(grcore_group_release(g, 7), GRCORE_OK);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

TEST(GroupMeter, TheLimitRefusesAnAllocationAMappingAndAChargeAlike) {
  Group w;
  EXPECT_EQ(grcore_group_memory_limit(w.g), GRCORE_UNLIMITED);
  const GRCORE_Allocator * al = grcore_group_allocator(w.g);
  const GRCORE_PageProvider * pp = grcore_group_page_provider(w.g);
  size_t page = pp->page_size;
  ASSERT_EQ(grcore_group_set_memory_limit(w.g, page + 1000), GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_limit(w.g), page + 1000);
  void * m = pp->map(pp->ctx, page);
  ASSERT_NE(m, nullptr);
  ASSERT_EQ(grcore_group_charge(w.g, 600), GRCORE_OK);
  // 400 bytes are left under the limit, and no reserve past it.
  EXPECT_EQ(grcore_group_charge(w.g, 401), GRCORE_ERR_LIMIT);
  EXPECT_EQ(al->malloc_fn(al->ctx, 401), nullptr);
  EXPECT_EQ(al->calloc_fn(al->ctx, 401, 1), nullptr);
  EXPECT_EQ(pp->map(pp->ctx, page), nullptr);
  EXPECT_EQ(grcore_group_memory_refusals(w.g), 4u);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), page + 600);
  EXPECT_EQ(grcore_group_memory_charged(w.g), 600u);
  // Exactly the limit is allowed.
  void * p = al->malloc_fn(al->ctx, 400);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), page + 1000);
  EXPECT_EQ(grcore_group_charge(w.g, 1), GRCORE_ERR_LIMIT);
  // Growing past it is refused and leaves the block as it was.
  EXPECT_EQ(al->realloc_fn(al->ctx, p, 401), nullptr);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), page + 1000);
  // Lowering the limit below what is in use takes nothing away; it refuses
  // until enough is given back.
  ASSERT_EQ(grcore_group_set_memory_limit(w.g, 100), GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), page + 1000);
  EXPECT_EQ(grcore_group_charge(w.g, 1), GRCORE_ERR_LIMIT);
  ASSERT_EQ(grcore_group_set_memory_limit(w.g, GRCORE_UNLIMITED), GRCORE_OK);
  EXPECT_EQ(grcore_group_charge(w.g, 1), GRCORE_OK);
  EXPECT_EQ(grcore_group_release(w.g, 601), GRCORE_OK);
  al->free_fn(al->ctx, p);
  pp->unmap(pp->ctx, m, page);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), 0u);
  EXPECT_EQ(grcore_group_memory_refusals(w.g), 7u);
}

TEST(GroupMeter, ABaseThatFailsGivesTheReservationBack) {
  // The meter is charged before the base is asked, so that the test against
  // the limit and the charge are one step; a base that then fails must leave
  // the meter where it was.
  TrackingAllocator t;
  FakePages f;
  Group w(t.get(), &f.vtable);
  const GRCORE_Allocator * al = grcore_group_allocator(w.g);
  const GRCORE_PageProvider * pp = grcore_group_page_provider(w.g);
  ASSERT_EQ(grcore_group_set_memory_limit(w.g, 1u << 20), GRCORE_OK);
  void * p = al->malloc_fn(al->ctx, 100);
  ASSERT_NE(p, nullptr);
  t.fail_at = t.calls + 1;
  EXPECT_EQ(al->malloc_fn(al->ctx, 200), nullptr);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), 100u);
  t.fail_at = t.calls + 1;
  EXPECT_EQ(al->calloc_fn(al->ctx, 2, 100), nullptr);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), 100u);
  t.fail_at = t.calls + 1;
  EXPECT_EQ(al->realloc_fn(al->ctx, p, 300), nullptr);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), 100u);
  t.fail_at = 0;
  f.fail = true;
  EXPECT_EQ(pp->map(pp->ctx, pp->page_size), nullptr);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), 100u);
  EXPECT_EQ(grcore_group_memory_blocks(w.g), 1u);
  EXPECT_EQ(grcore_group_memory_refusals(w.g), 0u); // the base failed, not the limit
  al->free_fn(al->ctx, p);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), 0u);
}

// Threads that own no context compile at once through the group's allocator
// and page provider, and charge and release a shared module's bytes. The
// meter returns to where it started. Under TSan this is the race check.
TEST(GroupMeter, ThreadsThatOwnNoContextUseTheMeterAndItReturnsToItsStart) {
  Group w;
  GRCORE_Context * c;
  ASSERT_EQ(grcore_context_create(w.g, nullptr, &c), GRCORE_OK);
  uint64_t start = grcore_group_memory_in_use(w.g);
  uint64_t blocks = grcore_group_memory_blocks(w.g);
  uint64_t context_start = grcore_context_memory_in_use(c);
  const GRCORE_Allocator * al = grcore_group_allocator(w.g);
  const GRCORE_PageProvider * pp = grcore_group_page_provider(w.g);
  constexpr int kThreads = 8;
  constexpr int kRounds = 2000;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; t++) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < kRounds; i++) {
        size_t n = 16 + static_cast<size_t>((t * 31 + i * 7) % 512);
        void * p = al->malloc_fn(al->ctx, n);
        void * q = al->calloc_fn(al->ctx, 3, n);
        if (p == nullptr || q == nullptr) {
          failures++;
        }
        p = al->realloc_fn(al->ctx, p, n * 2);
        if (grcore_group_charge(w.g, n) != GRCORE_OK) {
          failures++;
        }
        if (i % 50 == 0) {
          void * m = pp->map(pp->ctx, pp->page_size);
          if (m == nullptr) {
            failures++;
          } else {
            pp->unmap(pp->ctx, m, pp->page_size);
          }
        }
        if (grcore_group_release(w.g, n) != GRCORE_OK) {
          failures++;
        }
        al->free_fn(al->ctx, q);
        al->free_fn(al->ctx, p);
      }
    });
  }
  for (auto & th : threads) {
    th.join();
  }
  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), start);
  EXPECT_EQ(grcore_group_memory_blocks(w.g), blocks);
  EXPECT_EQ(grcore_group_memory_charged(w.g), 0u);
  EXPECT_GT(grcore_group_memory_peak(w.g), start);
  EXPECT_EQ(grcore_context_memory_in_use(c), context_start);
  EXPECT_EQ(grcore_context_destroy(c), GRCORE_OK);
}

// Threads racing for the last bytes under the limit never pass it together:
// with room for one charge, at most one holds one at any time, so the
// high-water mark is the limit. A test of the limit followed by a separate
// charge lets two threads both see room and both charge.
TEST(GroupMeter, ThreadsRacingForTheLastBytesNeverPassTheLimitTogether) {
  Group w;
  constexpr uint64_t kChunk = 4096;
  ASSERT_EQ(grcore_group_set_memory_limit(w.g, kChunk), GRCORE_OK);
  constexpr int kThreads = 8;
  constexpr int kRounds = 20000;
  std::atomic<uint64_t> granted{0};
  std::atomic<bool> go{false};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; t++) {
    threads.emplace_back([&] {
      while (!go.load()) {
      }
      for (int i = 0; i < kRounds; i++) {
        if (grcore_group_charge(w.g, kChunk) == GRCORE_OK) {
          granted++;
          EXPECT_EQ(grcore_group_release(w.g, kChunk), GRCORE_OK);
        }
      }
    });
  }
  go = true;
  for (auto & th : threads) {
    th.join();
  }
  EXPECT_GT(granted.load(), 0u);
  EXPECT_LE(grcore_group_memory_peak(w.g), kChunk);
  EXPECT_EQ(grcore_group_memory_in_use(w.g), 0u);
  EXPECT_EQ(grcore_group_memory_refusals(w.g),
      static_cast<uint64_t>(kThreads) * kRounds - granted.load());
}

TEST(GroupMeter, ALimitsRefusalIsLimitAndTheAllocatorFailingIsOom) {
  // The limit refuses: ERR_LIMIT, from a charge and from a group-level
  // structure charged to the meter (a shared region) alike.
  {
    Group w;
    ASSERT_EQ(grcore_group_set_memory_limit(w.g, grcore_group_memory_in_use(w.g)), GRCORE_OK);
    EXPECT_EQ(grcore_group_charge(w.g, 1), GRCORE_ERR_LIMIT);
    GRCORE_Region * r = nullptr;
    EXPECT_EQ(grcore_region_create(w.g, 0, 64, &r), GRCORE_ERR_LIMIT);
    EXPECT_EQ(grcore_group_memory_refusals(w.g), 2u);
  }
  // The allocator fails with no limit set: ERR_OOM, and nothing counted as a
  // refusal; the charge, which allocates nothing, still succeeds.
  {
    TrackingAllocator t;
    GRCORE_Group * g;
    ASSERT_EQ(grcore_group_create(t.get(), nullptr, &g), GRCORE_OK);
    t.fail_at = t.calls + 1;
    GRCORE_Region * r = nullptr;
    EXPECT_EQ(grcore_region_create(g, 0, 64, &r), GRCORE_ERR_OOM);
    t.fail_at = 0;
    EXPECT_EQ(grcore_group_memory_refusals(g), 0u);
    EXPECT_EQ(grcore_group_charge(g, 1), GRCORE_OK);
    EXPECT_EQ(grcore_group_release(g, 1), GRCORE_OK);
    EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
  }
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

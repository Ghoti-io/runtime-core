/**
 * @file
 *
 * Context groups.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

TEST(Group, CreateAndDestroyWithDefaults) {
  GRCORE_Group * g = nullptr;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  ASSERT_NE(g, nullptr);
  EXPECT_EQ(grcore_group_context_count(g), 0u);
  EXPECT_NE(grcore_group_allocator(g), nullptr);
  EXPECT_NE(grcore_group_page_provider(g), nullptr);
  EXPECT_EQ(grcore_group_memory_in_use(g), 0u);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

TEST(Group, NullArgumentsAreRefused) {
  EXPECT_EQ(grcore_group_create(nullptr, nullptr, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_destroy(nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_context_count(nullptr), 0u);
  EXPECT_EQ(grcore_group_port_count(nullptr), 0u);
  EXPECT_EQ(grcore_group_allocator(nullptr), nullptr);
  EXPECT_EQ(grcore_group_base_allocator(nullptr), nullptr);
  EXPECT_EQ(grcore_group_page_provider(nullptr), nullptr);
  EXPECT_EQ(grcore_group_memory_in_use(nullptr), 0u);
  EXPECT_EQ(grcore_group_memory_peak(nullptr), 0u);
  EXPECT_EQ(grcore_group_memory_blocks(nullptr), 0u);
}

TEST(Group, DestroyWithLiveContextsIsRefusedAndLeavesTheGroupIntact) {
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  GRCORE_Context *a, *b;
  ASSERT_EQ(grcore_context_create(g, nullptr, &a), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g, nullptr, &b), GRCORE_OK);
  EXPECT_EQ(grcore_group_context_count(g), 2u);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_context_count(g), 2u);
  EXPECT_EQ(grcore_context_destroy(a), GRCORE_OK);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_context_count(g), 1u);
  EXPECT_EQ(grcore_context_destroy(b), GRCORE_OK);
  EXPECT_EQ(grcore_group_context_count(g), 0u);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

TEST(Group, UsesTheAllocatorItWasGivenAndFreesWithIt) {
  TrackingAllocator t;
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(t.get(), nullptr, &g), GRCORE_OK);
  EXPECT_GT(t.live, 0);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
  EXPECT_EQ(t.live, 0);
}

TEST(Group, CreateFailureWritesNothing) {
  TrackingAllocator t;
  t.fail_at = 1;
  GRCORE_Group * g = reinterpret_cast<GRCORE_Group *>(1);
  EXPECT_EQ(grcore_group_create(t.get(), nullptr, &g), GRCORE_ERR_OOM);
  EXPECT_EQ(g, reinterpret_cast<GRCORE_Group *>(1));
  EXPECT_EQ(t.live, 0);
}

TEST(Group, ItsAllocatorChargesTheGroupNotAContext) {
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  GRCORE_Context * c;
  ASSERT_EQ(grcore_context_create(g, nullptr, &c), GRCORE_OK);
  const GRCORE_Allocator * a = grcore_group_allocator(g);
  void * p = a->malloc_fn(a->ctx, 256);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(grcore_group_memory_in_use(g), 256u);
  EXPECT_EQ(grcore_group_memory_blocks(g), 1u);
  EXPECT_EQ(grcore_context_memory_in_use(c), 0u);
  a->free_fn(a->ctx, p);
  EXPECT_EQ(grcore_group_memory_in_use(g), 0u);
  EXPECT_EQ(grcore_group_memory_peak(g), 256u);
  EXPECT_EQ(grcore_context_destroy(c), GRCORE_OK);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

TEST(Group, ItsBaseAllocatorIsTheOneItWasGiven) {
  TrackingAllocator t;
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(t.get(), nullptr, &g), GRCORE_OK);
  EXPECT_EQ(grcore_group_base_allocator(g), t.get());
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  EXPECT_EQ(grcore_group_base_allocator(g), grcore_allocator_default());
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

/* Everything the meters of a group and of one of its contexts report. */
static std::vector<uint64_t> meters(const GRCORE_Group * g, const GRCORE_Context * c) {
  return {grcore_group_memory_in_use(g), grcore_group_memory_peak(g),
      grcore_group_memory_blocks(g), grcore_group_memory_refusals(g),
      grcore_context_memory_in_use(c), grcore_context_memory_peak(c),
      grcore_context_memory_blocks(c), grcore_context_memory_refusals(c)};
}

TEST(Group, ItsBaseAllocatorMovesNoMeterAndMeetsNoLimit) {
  TrackingAllocator t;
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(t.get(), nullptr, &g), GRCORE_OK);
  GRCORE_Context * c;
  ASSERT_EQ(grcore_context_create(g, nullptr, &c), GRCORE_OK);
  /* Something on each meter, so that a change in either direction shows. */
  const GRCORE_Allocator * counted = grcore_group_allocator(g);
  void * on_group = counted->malloc_fn(counted->ctx, 256);
  const GRCORE_Allocator * own = grcore_context_allocator(c);
  void * on_context = own->malloc_fn(own->ctx, 128);
  ASSERT_NE(on_group, nullptr);
  ASSERT_NE(on_context, nullptr);
  const GRCORE_Allocator * base = grcore_group_base_allocator(g);
  for (bool full : {false, true}) {
    if (full) {
      ASSERT_EQ(grcore_group_set_memory_limit(g, grcore_group_memory_in_use(g)), GRCORE_OK);
    }
    const std::vector<uint64_t> before = meters(g, c);
    void * p = base->malloc_fn(base->ctx, 4096);
    void * q = base->calloc_fn(base->ctx, 16, 512);
    ASSERT_NE(p, nullptr);
    ASSERT_NE(q, nullptr);
    EXPECT_EQ(meters(g, c), before) << "full " << full;
    p = base->realloc_fn(base->ctx, p, 65536);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(meters(g, c), before) << "full " << full;
    base->free_fn(base->ctx, p);
    base->free_fn(base->ctx, q);
    EXPECT_EQ(meters(g, c), before) << "full " << full;
  }
  /* The control: the limit was in force for the counted allocator. */
  EXPECT_EQ(counted->malloc_fn(counted->ctx, 1), nullptr);
  own->free_fn(own->ctx, on_context);
  counted->free_fn(counted->ctx, on_group);
  EXPECT_EQ(grcore_context_destroy(c), GRCORE_OK);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
  EXPECT_EQ(t.live, 0);
}

TEST(Group, ABlockOfItsBaseAllocatorOutlivesTheContextAndTheGroup) {
  TrackingAllocator t;
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(t.get(), nullptr, &g), GRCORE_OK);
  const GRCORE_Allocator * base = grcore_group_base_allocator(g);
  void * first = nullptr;
  void * second = nullptr;
  std::thread([&] {
    GRCORE_Context * c;
    ASSERT_EQ(grcore_context_create(g, nullptr, &c), GRCORE_OK);
    first = base->malloc_fn(base->ctx, 64);
    second = base->malloc_fn(base->ctx, 64);
    EXPECT_EQ(grcore_context_destroy(c), GRCORE_OK);
  }).join();
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  std::thread([&] {
    const GRCORE_Allocator * a = grcore_group_base_allocator(g);
    a->free_fn(a->ctx, first);
  }).join();
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
  EXPECT_EQ(t.live, 1);
  base->free_fn(base->ctx, second);
  EXPECT_EQ(t.live, 0);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

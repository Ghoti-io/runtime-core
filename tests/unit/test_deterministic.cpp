/**
 * @file
 *
 * The deterministic-context policy (RC-15): the option, the host-supplied
 * seed it requires, and a region it holds alone.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/b/region.h>
#include <ghoti.io/runtime-core/b/seeds.h>

#include <thread>

namespace {

GRCORE_Options * deterministic_options(bool on = true) {
  GRCORE_Options * o = nullptr;
  EXPECT_EQ(grcore_options_create(nullptr, &o), GRCORE_OK);
  EXPECT_EQ(grcore_options_set_deterministic(o, on), GRCORE_OK);
  return o;
}

struct Group {
  GRCORE_Group * g = nullptr;
  explicit Group(bool seeded) {
    EXPECT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
    if (seeded) {
      EXPECT_EQ(grcore_group_seed(g, 1234), GRCORE_OK);
    }
  }
  ~Group() { EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK); }
};

} // namespace

TEST(Deterministic, TheOptionRoundTripsIsClonedAndDefaultsOff) {
  GRCORE_Options * o = nullptr;
  ASSERT_EQ(grcore_options_create(nullptr, &o), GRCORE_OK);
  EXPECT_FALSE(grcore_options_get_deterministic(o));
  EXPECT_FALSE(grcore_options_get_deterministic(nullptr));
  EXPECT_EQ(grcore_options_set_deterministic(nullptr, true), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_options_set_deterministic(o, true), GRCORE_OK);
  EXPECT_TRUE(grcore_options_get_deterministic(o));
  Group g(true);
  GRCORE_Context * c = nullptr;
  ASSERT_EQ(grcore_context_create(g.g, o, &c), GRCORE_OK);
  grcore_options_destroy(o);
  EXPECT_TRUE(grcore_context_deterministic(c)) << "copied at create";
  EXPECT_TRUE(grcore_options_get_deterministic(grcore_context_options(c)));
  bool other = false;
  std::thread([&] { other = grcore_context_deterministic(c); }).join();
  EXPECT_TRUE(other) << "any thread may read it";
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  EXPECT_FALSE(grcore_context_deterministic(nullptr));
}

TEST(Deterministic, ADeterministicContextNeedsAHostSuppliedSeed) {
  GRCORE_Options * o = deterministic_options();
  Group unseeded(false);
  EXPECT_FALSE(grcore_group_seed_supplied(unseeded.g)) << "drawn from the system";
  GRCORE_Context * c = nullptr;
  EXPECT_EQ(grcore_context_create(unseeded.g, o, &c), GRCORE_ERR_INVALID);
  EXPECT_EQ(c, nullptr);
  EXPECT_EQ(grcore_group_context_count(unseeded.g), 0u);
  // A non-deterministic context needs nothing.
  GRCORE_Options * plain = deterministic_options(false);
  ASSERT_EQ(grcore_context_create(unseeded.g, plain, &c), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  grcore_options_destroy(plain);
  // Supplied, then drawn again: no longer supplied.
  Group g(false);
  ASSERT_EQ(grcore_group_seed(g.g, 7), GRCORE_OK);
  EXPECT_TRUE(grcore_group_seed_supplied(g.g));
  ASSERT_EQ(grcore_group_seed_random(g.g), GRCORE_OK);
  EXPECT_FALSE(grcore_group_seed_supplied(g.g));
  EXPECT_EQ(grcore_context_create(g.g, o, &c), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_group_seed(g.g, 7), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g.g, o, &c), GRCORE_OK);
  EXPECT_EQ(grcore_context_seed(c), grcore_context_seed(c));
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  EXPECT_FALSE(grcore_group_seed_supplied(nullptr));
  grcore_options_destroy(o);
}

TEST(Deterministic, TwoGroupsWithOneSuppliedSeedGiveTheSameContextSeeds) {
  GRCORE_Options * o = deterministic_options();
  uint64_t seeds[2][3];
  for (int run = 0; run < 2; run++) {
    Group g(true);
    GRCORE_Context * c[3];
    for (int i = 0; i < 3; i++) {
      ASSERT_EQ(grcore_context_create(g.g, o, &c[i]), GRCORE_OK);
      seeds[run][i] = grcore_context_seed(c[i]);
    }
    for (int i = 0; i < 3; i++) {
      ASSERT_EQ(grcore_context_destroy(c[i]), GRCORE_OK);
    }
  }
  for (int i = 0; i < 3; i++) {
    EXPECT_EQ(seeds[0][i], seeds[1][i]);
  }
  grcore_options_destroy(o);
}

TEST(Deterministic, ADeterministicContextHoldsARegionAlone) {
  GRCORE_Options * det = deterministic_options();
  Group g(true);
  GRCORE_Context * d = nullptr;
  GRCORE_Context * a = nullptr;
  GRCORE_Context * b = nullptr;
  // a and b are granted shared memory (RC-13), so that they can share.
  GRCORE_Options * sharing = nullptr;
  ASSERT_EQ(grcore_options_create(nullptr, &sharing), GRCORE_OK);
  ASSERT_EQ(grcore_options_set_capabilities(sharing, GRCORE_CAPABILITY_SHARED_MEMORY), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g.g, det, &d), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g.g, sharing, &a), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g.g, sharing, &b), GRCORE_OK);
  grcore_options_destroy(sharing);
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(g.g, 4096, 4096, &r), GRCORE_OK);
  // Ordinary contexts share it; a deterministic one then cannot join.
  ASSERT_EQ(grcore_context_region_attach(a, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(b, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_region_attach(d, r), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_region_count(d), 0u) << "a refusal claims nothing";
  ASSERT_EQ(grcore_context_region_detach(a, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_region_attach(d, r), GRCORE_ERR_INVALID) << "b still has it";
  ASSERT_EQ(grcore_context_region_detach(b, r), GRCORE_OK);
  // Alone, it may; and then nobody else may.
  ASSERT_EQ(grcore_context_region_attach(d, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(d, r), GRCORE_OK) << "again is once";
  EXPECT_EQ(grcore_context_region_attach(a, r), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_region_count(a), 0u);
  ASSERT_EQ(grcore_context_region_detach(d, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(a, r), GRCORE_OK) << "a detach lets go";
  ASSERT_EQ(grcore_context_region_detach(a, r), GRCORE_OK);
  // Destroying the deterministic context lets go too.
  ASSERT_EQ(grcore_context_region_attach(d, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(d), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(a, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(b, r), GRCORE_OK);
  grcore_region_release(r);
  ASSERT_EQ(grcore_context_destroy(a), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(b), GRCORE_OK);
  grcore_options_destroy(det);
}

TEST(Deterministic, TwoDeterministicContextsCannotShareARegion) {
  GRCORE_Options * det = deterministic_options();
  Group g(true);
  GRCORE_Context * d1 = nullptr;
  GRCORE_Context * d2 = nullptr;
  ASSERT_EQ(grcore_context_create(g.g, det, &d1), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g.g, det, &d2), GRCORE_OK);
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(g.g, 64, 4096, &r), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(d1, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_region_attach(d2, r), GRCORE_ERR_INVALID);
  grcore_region_release(r);
  ASSERT_EQ(grcore_context_destroy(d1), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(d2), GRCORE_OK);
  grcore_options_destroy(det);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

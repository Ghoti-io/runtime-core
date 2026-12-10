/**
 * @file
 *
 * Capabilities (RC-13): shared memory and the right to block, granted by the
 * host at creation and denied unless granted; never shared memory for a
 * deterministic context.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include "../../src/b/options_internal.h"

#include <ghoti.io/runtime-core/b/region.h>
#include <ghoti.io/runtime-core/b/seeds.h>

namespace {

struct Group {
  GRCORE_Group * g = nullptr;
  Group() {
    EXPECT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
    EXPECT_EQ(grcore_group_seed(g, 99), GRCORE_OK);
  }
  ~Group() { EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK); }
};

GRCORE_Options * granting(GRCORE_Capabilities caps, bool deterministic = false) {
  GRCORE_Options * o = nullptr;
  EXPECT_EQ(grcore_options_create(nullptr, &o), GRCORE_OK);
  EXPECT_EQ(grcore_options_set_capabilities(o, caps), GRCORE_OK);
  EXPECT_EQ(grcore_options_set_deterministic(o, deterministic), GRCORE_OK);
  return o;
}

} // namespace

TEST(Capabilities, NothingIsGrantedUnlessSet) {
  Group g;
  GRCORE_Context * c = nullptr;
  ASSERT_EQ(grcore_context_create(g.g, nullptr, &c), GRCORE_OK);
  EXPECT_EQ(grcore_context_capabilities(c), 0u);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  GRCORE_Options * o = nullptr;
  ASSERT_EQ(grcore_options_create(nullptr, &o), GRCORE_OK);
  EXPECT_EQ(grcore_options_get_capabilities(o), 0u);
  ASSERT_EQ(grcore_context_create(g.g, o, &c), GRCORE_OK);
  EXPECT_EQ(grcore_context_capabilities(c), 0u);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  grcore_options_destroy(o);
  EXPECT_EQ(grcore_context_capabilities(nullptr), 0u);
  EXPECT_EQ(grcore_options_get_capabilities(nullptr), 0u);
}

TEST(Capabilities, TheSetIsFixedAtCreationAndCloned) {
  Group g;
  GRCORE_Options * o = granting(GRCORE_CAPABILITY_SHARED_MEMORY | GRCORE_CAPABILITY_BLOCK);
  EXPECT_EQ(grcore_options_get_capabilities(o), GRCORE_CAPABILITIES_ALL);
  GRCORE_Options * copy = nullptr;
  ASSERT_EQ(grcore_options_clone(o, nullptr, &copy), GRCORE_OK);
  EXPECT_EQ(grcore_options_get_capabilities(copy), GRCORE_CAPABILITIES_ALL);
  grcore_options_destroy(copy);
  GRCORE_Context * c = nullptr;
  ASSERT_EQ(grcore_context_create(g.g, o, &c), GRCORE_OK);
  // A later change to the options does not reach the context.
  ASSERT_EQ(grcore_options_set_capabilities(o, GRCORE_CAPABILITY_BLOCK), GRCORE_OK);
  EXPECT_EQ(grcore_options_get_capabilities(o), GRCORE_CAPABILITY_BLOCK) << "replaced, not or-ed";
  EXPECT_EQ(grcore_context_capabilities(c), GRCORE_CAPABILITIES_ALL);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  GRCORE_Context * b = nullptr;
  ASSERT_EQ(grcore_context_create(g.g, o, &b), GRCORE_OK);
  EXPECT_EQ(grcore_context_capabilities(b), GRCORE_CAPABILITY_BLOCK);
  ASSERT_EQ(grcore_context_destroy(b), GRCORE_OK);
  grcore_options_destroy(o);
}

TEST(Capabilities, AnUndefinedBitIsRefusedAndLeavesTheSet) {
  GRCORE_Options * o = granting(GRCORE_CAPABILITY_BLOCK);
  EXPECT_EQ(grcore_options_set_capabilities(o, UINT32_C(1) << 2), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_options_set_capabilities(o, GRCORE_CAPABILITY_SHARED_MEMORY | (UINT32_C(1) << 31)),
      GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_options_get_capabilities(o), GRCORE_CAPABILITY_BLOCK);
  EXPECT_EQ(grcore_options_set_capabilities(nullptr, 0), GRCORE_ERR_INVALID);
  grcore_options_destroy(o);
}

TEST(Capabilities, ADeterministicContextIsNeverGrantedSharedMemory) {
  Group g;
  size_t before = grcore_group_context_count(g.g);
  // Either order of setting the two is refused at creation.
  GRCORE_Options * a = granting(GRCORE_CAPABILITY_SHARED_MEMORY, true);
  GRCORE_Options * b = nullptr;
  ASSERT_EQ(grcore_options_create(nullptr, &b), GRCORE_OK);
  ASSERT_EQ(grcore_options_set_deterministic(b, true), GRCORE_OK);
  ASSERT_EQ(grcore_options_set_capabilities(b, GRCORE_CAPABILITIES_ALL), GRCORE_OK);
  for (GRCORE_Options * o : {a, b}) {
    GRCORE_Context * c = reinterpret_cast<GRCORE_Context *>(&before);
    EXPECT_EQ(grcore_context_create(g.g, o, &c), GRCORE_ERR_INVALID);
    EXPECT_EQ(c, reinterpret_cast<GRCORE_Context *>(&before)) << "nothing written";
    EXPECT_EQ(grcore_group_context_count(g.g), before) << "nothing created";
  }
  // The right to block alone is allowed, and so is shared memory alone.
  GRCORE_Options * block = granting(GRCORE_CAPABILITY_BLOCK, true);
  GRCORE_Context * c = nullptr;
  ASSERT_EQ(grcore_context_create(g.g, block, &c), GRCORE_OK);
  EXPECT_EQ(grcore_context_capabilities(c), GRCORE_CAPABILITY_BLOCK);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  ASSERT_EQ(grcore_options_set_deterministic(a, false), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g.g, a, &c), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  grcore_options_destroy(a);
  grcore_options_destroy(b);
  grcore_options_destroy(block);
}

TEST(Capabilities, SharingARegionNeedsSharedMemoryOnEverySide) {
  Group g;
  GRCORE_Options * sharing = granting(GRCORE_CAPABILITY_SHARED_MEMORY);
  GRCORE_Options * plain = granting(GRCORE_CAPABILITY_BLOCK); // not shared memory
  GRCORE_Context * s1 = nullptr;
  GRCORE_Context * s2 = nullptr;
  GRCORE_Context * p1 = nullptr;
  GRCORE_Context * p2 = nullptr;
  ASSERT_EQ(grcore_context_create(g.g, sharing, &s1), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g.g, sharing, &s2), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g.g, plain, &p1), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g.g, plain, &p2), GRCORE_OK);
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(g.g, 4096, 4096, &r), GRCORE_OK);

  // Two granted contexts share it; an ungranted one cannot join.
  ASSERT_EQ(grcore_context_region_attach(s1, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(s2, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_region_attach(p1, r), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_region_count(p1), 0u) << "a refusal claims nothing";
  ASSERT_EQ(grcore_context_region_detach(s1, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_region_attach(p1, r), GRCORE_ERR_INVALID) << "s2 still has it";
  ASSERT_EQ(grcore_context_region_detach(s2, r), GRCORE_OK);

  // Alone, an ungranted context may hold it, and then nobody else may,
  // granted or not.
  ASSERT_EQ(grcore_context_region_attach(p1, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_region_attach(s1, r), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_region_attach(p2, r), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_context_region_detach(p1, r), GRCORE_OK);

  // A granted context holding it shuts out an ungranted one only while it
  // holds it.
  ASSERT_EQ(grcore_context_region_attach(s1, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_region_attach(p2, r), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_context_region_detach(s1, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(p2, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_detach(p2, r), GRCORE_OK);

  grcore_region_release(r);
  for (GRCORE_Context * c : {s1, s2, p1, p2}) {
    ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  }
  grcore_options_destroy(sharing);
  grcore_options_destroy(plain);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

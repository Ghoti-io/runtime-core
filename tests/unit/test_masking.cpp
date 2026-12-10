/**
 * @file
 *
 * The index-masking policy and the masking sequence (RC-20, AD-24 as
 * amended): the mask agrees with the comparison everywhere it is defined, the
 * masked index is the index in range and 0 out of it with the policy on and
 * the index itself with it off, and the policy is an option fixed into a
 * context at its creation.
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/b/masking.h>

#include "../../src/b/options_internal.h"

#include <cstdint>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t kTop = (UINT64_C(1) << 63) - 1; // the largest defined value

std::vector<uint64_t> edges() {
  std::vector<uint64_t> v;
  for (uint64_t i = 0; i < 64; i++) {
    v.push_back(i);
  }
  for (uint64_t k = 6; k < 63; k++) {
    uint64_t p = UINT64_C(1) << k;
    v.push_back(p - 1);
    v.push_back(p);
    v.push_back(p + 1);
  }
  v.push_back(kTop - 1);
  v.push_back(kTop);
  return v;
}

// Indices past the lengths' domain: 2^63 and up, which an engine reaches by
// converting a negative number. Each masks to 0 against every length.
std::vector<uint64_t> huge_indices() {
  std::vector<uint64_t> v;
  for (uint64_t k = 0; k < 64; k++) {
    v.push_back(UINT64_MAX - k);
    v.push_back((UINT64_C(1) << 63) + k);
  }
  for (uint64_t k = 0; k < 63; k++) {
    v.push_back((UINT64_C(1) << 63) | (UINT64_C(1) << k));
  }
  return v;
}

} // namespace

TEST(Masking, TheMaskIsTheComparisonEverywhereItIsDefined) {
  const auto values = edges();
  size_t pairs = 0;
  for (uint64_t index : values) {
    for (uint64_t length : values) {
      uint64_t want = index < length ? UINT64_MAX : 0;
      ASSERT_EQ(grcore_index_mask(index, length), want) << index << " " << length;
      pairs++;
    }
  }
  EXPECT_GT(pairs, 30000u) << "the sweep saw the population it claims";
  size_t huge = 0;
  for (uint64_t index : huge_indices()) {
    for (uint64_t length : values) {
      ASSERT_EQ(grcore_index_mask(index, length), 0u) << index << " " << length;
      huge++;
    }
  }
  EXPECT_GT(huge, 30000u);
  // Length 0: nothing is in range.
  EXPECT_EQ(grcore_index_mask(0, 0), 0u);
  EXPECT_EQ(grcore_index_mask(kTop, 0), 0u);
}

TEST(Masking, TheMaskedIndexFollowsThePolicy) {
  const auto values = edges();
  for (uint64_t index : values) {
    for (uint64_t length : values) {
      uint64_t on = grcore_index_masked(index, length, true);
      ASSERT_EQ(on, index < length ? index : 0u) << index << " " << length;
      ASSERT_EQ(grcore_index_masked(index, length, false), index)
          << index << " " << length;
    }
  }
}

TEST(Masking, AMaskedAccessAfterAPassedCheckReadsTheElement) {
  // The pattern a helper uses: check, then index with the masked value.
  const std::vector<uint64_t> storage = {10, 20, 30, 40};
  for (bool masking : {true, false}) {
    uint64_t sum = 0;
    for (uint64_t i = 0; i < 6; i++) {
      if (i >= storage.size()) {
        continue; // the check refuses
      }
      sum += storage[grcore_index_masked(i, storage.size(), masking)];
    }
    EXPECT_EQ(sum, 100u) << masking;
  }
}

TEST(Masking, ThePolicyIsOnByDefaultAndAnOptionCanSwitchItOff) {
  EXPECT_TRUE(grcore_options_get_index_masking(nullptr));
  EXPECT_TRUE(grcore_context_index_masking(nullptr)) << "the safe answer";
  EXPECT_EQ(grcore_options_set_index_masking(nullptr, false), GRCORE_ERR_INVALID);
  GRCORE_Options * o = nullptr;
  ASSERT_EQ(grcore_options_create(nullptr, &o), GRCORE_OK);
  EXPECT_TRUE(grcore_options_get_index_masking(o));
  ASSERT_EQ(grcore_options_set_index_masking(o, false), GRCORE_OK);
  EXPECT_FALSE(grcore_options_get_index_masking(o));
  GRCORE_Options * copy = nullptr;
  ASSERT_EQ(grcore_options_clone(o, nullptr, &copy), GRCORE_OK);
  EXPECT_FALSE(grcore_options_get_index_masking(copy)) << "a clone keeps it";
  GRCORE_Group * g = nullptr;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  GRCORE_Context * off = nullptr;
  ASSERT_EQ(grcore_context_create(g, o, &off), GRCORE_OK);
  // The context copied it: changing the options afterwards changes nothing.
  ASSERT_EQ(grcore_options_set_index_masking(o, true), GRCORE_OK);
  EXPECT_FALSE(grcore_context_index_masking(off));
  GRCORE_Context * on = nullptr;
  ASSERT_EQ(grcore_context_create(g, o, &on), GRCORE_OK);
  EXPECT_TRUE(grcore_context_index_masking(on));
  // Any thread may read it.
  bool seen = true;
  std::thread([&] { seen = grcore_context_index_masking(off); }).join();
  EXPECT_FALSE(seen);
  EXPECT_EQ(grcore_context_destroy(off), GRCORE_OK);
  EXPECT_EQ(grcore_context_destroy(on), GRCORE_OK);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
  grcore_options_destroy(copy);
  grcore_options_destroy(o);
}

TEST(Masking, AContextWithDefaultOptionsMasks) {
  RunWorld w;
  EXPECT_TRUE(grcore_context_index_masking(w.ctx));
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

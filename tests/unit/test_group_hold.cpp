/**
 * @file
 *
 * Holds on a group (RC-33, b/group.h): each kind keeps the group alive and
 * names itself as the reason destroy is refused.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/b/charge.h>
#include <ghoti.io/runtime-core/b/region.h>

#include <cstring>
#include <thread>
#include <vector>

namespace {

struct Kind {
  GRCORE_GroupHold hold;
  GRCORE_GroupBusy busy;
  const char * name;
};
const Kind kKinds[] = {
    {GRCORE_GROUP_HOLD_DATA, GRCORE_GROUP_BUSY_HOLD_DATA, "data hold"},
    {GRCORE_GROUP_HOLD_PROGRAM, GRCORE_GROUP_BUSY_HOLD_PROGRAM, "program hold"},
    {GRCORE_GROUP_HOLD_TASK, GRCORE_GROUP_BUSY_HOLD_TASK, "task hold"},
};

} // namespace

TEST(GroupHold, EachKindRefusesDestroyNamesItselfAndIsAllowedAfterItsRelease) {
  for (const Kind & k : kKinds) {
    GRCORE_Group * g;
    ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
    EXPECT_EQ(grcore_group_busy(g), GRCORE_GROUP_IDLE);
    ASSERT_EQ(grcore_group_hold(g, k.hold), GRCORE_OK);
    ASSERT_EQ(grcore_group_hold(g, k.hold), GRCORE_OK);
    EXPECT_EQ(grcore_group_hold_count(g, k.hold), 2u);
    for (const Kind & other : kKinds) {
      if (other.hold != k.hold) {
        EXPECT_EQ(grcore_group_hold_count(g, other.hold), 0u);
      }
    }
    EXPECT_EQ(grcore_group_busy(g), k.busy);
    EXPECT_STREQ(grcore_group_busy_name(grcore_group_busy(g)), k.name);
    EXPECT_EQ(grcore_group_destroy(g), GRCORE_ERR_INVALID) << k.name;
    ASSERT_EQ(grcore_group_unhold(g, k.hold), GRCORE_OK);
    EXPECT_EQ(grcore_group_destroy(g), GRCORE_ERR_INVALID) << "one is left";
    ASSERT_EQ(grcore_group_unhold(g, k.hold), GRCORE_OK);
    EXPECT_EQ(grcore_group_unhold(g, k.hold), GRCORE_ERR_INVALID) << "never below zero";
    EXPECT_EQ(grcore_group_hold_count(g, k.hold), 0u);
    EXPECT_EQ(grcore_group_busy(g), GRCORE_GROUP_IDLE);
    EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
  }
}

TEST(GroupHold, TheReasonsComeInTheirOrderAsEachIsGivenBack) {
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  GRCORE_Context * c;
  ASSERT_EQ(grcore_context_create(g, nullptr, &c), GRCORE_OK);
  GRCORE_Port * port;
  ASSERT_EQ(grcore_context_port(c, &port), GRCORE_OK);
  ASSERT_EQ(grcore_group_charge(g, 10), GRCORE_OK);
  GRCORE_Region * r;
  ASSERT_EQ(grcore_region_create(g, 8, 8, &r), GRCORE_OK);
  ASSERT_EQ(grcore_context_charge_external(c, 10), GRCORE_OK);
  GRCORE_InFlightCharge moving{};
  ASSERT_EQ(grcore_charge_detach(c, 10, &moving), GRCORE_OK);
  for (const Kind & k : kKinds) {
    ASSERT_EQ(grcore_group_hold(g, k.hold), GRCORE_OK);
  }
  std::vector<GRCORE_GroupBusy> seen;
  seen.push_back(grcore_group_busy(g));
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  seen.push_back(grcore_group_busy(g));
  grcore_port_release(port);
  seen.push_back(grcore_group_busy(g));
  ASSERT_EQ(grcore_group_release(g, 10), GRCORE_OK);
  seen.push_back(grcore_group_busy(g));
  grcore_region_release(r);
  seen.push_back(grcore_group_busy(g));
  ASSERT_EQ(grcore_charge_drop(&moving), GRCORE_OK);
  for (const Kind & k : kKinds) {
    seen.push_back(grcore_group_busy(g));
    EXPECT_EQ(grcore_group_destroy(g), GRCORE_ERR_INVALID);
    ASSERT_EQ(grcore_group_unhold(g, k.hold), GRCORE_OK);
  }
  seen.push_back(grcore_group_busy(g));
  EXPECT_EQ(seen, (std::vector<GRCORE_GroupBusy>{GRCORE_GROUP_BUSY_CONTEXTS,
                      GRCORE_GROUP_BUSY_PORTS, GRCORE_GROUP_BUSY_CHARGED,
                      GRCORE_GROUP_BUSY_REGIONS, GRCORE_GROUP_BUSY_IN_FLIGHT,
                      GRCORE_GROUP_BUSY_HOLD_DATA, GRCORE_GROUP_BUSY_HOLD_PROGRAM,
                      GRCORE_GROUP_BUSY_HOLD_TASK, GRCORE_GROUP_IDLE}));
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

TEST(GroupHold, EveryReasonHasItsOwnNameAndBadArgumentsAreRefused) {
  std::vector<std::string> names;
  for (int b = GRCORE_GROUP_IDLE; b <= GRCORE_GROUP_BUSY_HOLD_TASK; b++) {
    names.push_back(grcore_group_busy_name(static_cast<GRCORE_GroupBusy>(b)));
  }
  for (size_t i = 0; i < names.size(); i++) {
    for (size_t j = i + 1; j < names.size(); j++) {
      EXPECT_NE(names[i], names[j]);
    }
  }
  EXPECT_STREQ(grcore_group_busy_name(static_cast<GRCORE_GroupBusy>(99)), "unknown");
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  auto bad = static_cast<GRCORE_GroupHold>(GRCORE_GROUP_HOLD_KIND_COUNT);
  EXPECT_EQ(grcore_group_hold(g, bad), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_unhold(g, bad), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_hold_count(g, bad), 0u);
  EXPECT_EQ(grcore_group_hold(nullptr, GRCORE_GROUP_HOLD_DATA), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_unhold(nullptr, GRCORE_GROUP_HOLD_DATA), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_hold_count(nullptr, GRCORE_GROUP_HOLD_DATA), 0u);
  EXPECT_EQ(grcore_group_busy(nullptr), GRCORE_GROUP_IDLE);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

TEST(GroupHold, ManyThreadsHoldingAndGivingBackLeaveTheCountExact) {
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  constexpr int kThreads = 8;
  constexpr int kEach = 5000;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; t++) {
    threads.emplace_back([&, t] {
      auto kind = static_cast<GRCORE_GroupHold>(t % GRCORE_GROUP_HOLD_KIND_COUNT);
      for (int i = 0; i < kEach; i++) {
        EXPECT_EQ(grcore_group_hold(g, kind), GRCORE_OK);
      }
      for (int i = 0; i < kEach - 1; i++) {
        EXPECT_EQ(grcore_group_unhold(g, kind), GRCORE_OK);
      }
    });
  }
  for (auto & t : threads) {
    t.join();
  }
  uint64_t total = 0;
  for (int k = 0; k < GRCORE_GROUP_HOLD_KIND_COUNT; k++) {
    total += grcore_group_hold_count(g, static_cast<GRCORE_GroupHold>(k));
  }
  EXPECT_EQ(total, uint64_t{kThreads}) << "one left per thread";
  for (int t = 0; t < kThreads; t++) {
    ASSERT_EQ(grcore_group_unhold(g, static_cast<GRCORE_GroupHold>(t % GRCORE_GROUP_HOLD_KIND_COUNT)),
        GRCORE_OK);
  }
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

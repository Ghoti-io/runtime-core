/**
 * @file
 *
 * External charges and charges that move between contexts (RC-22, RC-32,
 * b/charge.h): on the context's meter, refused like an allocation, and while
 * moving charged to exactly one payer.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/b/charge.h>

#include <thread>

namespace {

/* Two contexts of one group. */
struct Pair {
  GRCORE_Group * group = nullptr;
  GRCORE_Context * a = nullptr;
  GRCORE_Context * b = nullptr;
  Pair() {
    EXPECT_EQ(grcore_group_create(nullptr, nullptr, &group), GRCORE_OK);
    EXPECT_EQ(grcore_context_create(group, nullptr, &a), GRCORE_OK);
    EXPECT_EQ(grcore_context_create(group, nullptr, &b), GRCORE_OK);
  }
  ~Pair() {
    EXPECT_EQ(grcore_context_destroy(a), GRCORE_OK);
    EXPECT_EQ(grcore_context_destroy(b), GRCORE_OK);
    EXPECT_EQ(grcore_group_destroy(group), GRCORE_OK);
  }
};

} // namespace

TEST(Charge, ExternalBytesAreOnTheMeterAndComeOffExactly) {
  RunWorld w;
  uint64_t base = grcore_context_memory_in_use(w.ctx);
  uint64_t blocks = grcore_context_memory_blocks(w.ctx);
  ASSERT_EQ(grcore_context_charge_external(w.ctx, 5000), GRCORE_OK);
  ASSERT_EQ(grcore_context_charge_external(w.ctx, 0), GRCORE_OK);
  EXPECT_EQ(grcore_context_memory_in_use(w.ctx), base + 5000);
  EXPECT_EQ(grcore_context_memory_external(w.ctx), 5000u);
  EXPECT_EQ(grcore_context_memory_blocks(w.ctx), blocks) << "a charge adds bytes, not a block";
  EXPECT_GE(grcore_context_memory_peak(w.ctx), base + 5000);
  EXPECT_EQ(grcore_context_release_external(w.ctx, 5001), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_memory_external(w.ctx), 5000u) << "nothing changed";
  ASSERT_EQ(grcore_context_release_external(w.ctx, 3000), GRCORE_OK);
  ASSERT_EQ(grcore_context_release_external(w.ctx, 2000), GRCORE_OK);
  EXPECT_EQ(grcore_context_release_external(w.ctx, 1), GRCORE_ERR_INVALID) << "released once";
  EXPECT_EQ(grcore_context_memory_in_use(w.ctx), base);
  EXPECT_EQ(grcore_context_memory_external(w.ctx), 0u);
  EXPECT_EQ(grcore_context_memory_external(nullptr), 0u);
  EXPECT_EQ(grcore_context_charge_external(nullptr, 1), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_release_external(nullptr, 0), GRCORE_ERR_INVALID);
}

TEST(Charge, AChargePastTheBudgetIsServedFromTheReserveAndRefusedPastIt) {
  RunWorld w(GRCORE_UNLIMITED, GRCORE_UNLIMITED, 4096);
  uint64_t base = grcore_context_memory_in_use(w.ctx);
  ASSERT_EQ(grcore_context_set_memory_bytes(w.ctx, base + 1000), GRCORE_OK);
  ASSERT_EQ(grcore_context_charge_external(w.ctx, 1000), GRCORE_OK) << "at the budget";
  EXPECT_FALSE(grcore_context_request_pending(w.ctx, GRCORE_REQUEST_MEMORY));
  ASSERT_EQ(grcore_context_charge_external(w.ctx, 2000), GRCORE_OK) << "in the reserve";
  EXPECT_TRUE(grcore_context_request_pending(w.ctx, GRCORE_REQUEST_MEMORY))
      << "past the budget the memory request is posted, as for an allocation";
  uint64_t refusals = grcore_context_memory_refusals(w.ctx);
  EXPECT_EQ(grcore_context_charge_external(w.ctx, 4000), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_context_memory_refusals(w.ctx), refusals + 1);
  EXPECT_EQ(grcore_context_memory_external(w.ctx), 3000u) << "nothing charged";
  EXPECT_EQ(grcore_context_memory_in_use(w.ctx), base + 3000);
  EXPECT_EQ(grcore_context_charge_external(w.ctx, UINT64_MAX), GRCORE_ERR_LIMIT);
  ASSERT_EQ(grcore_context_release_external(w.ctx, 3000), GRCORE_OK);
}

TEST(Charge, AnotherThreadIsRefusedAndChangesNothing) {
  RunWorld w;
  ASSERT_EQ(grcore_context_charge_external(w.ctx, 100), GRCORE_OK);
  GRCORE_Result charge = GRCORE_OK, release = GRCORE_OK, detach = GRCORE_OK, adopt = GRCORE_OK;
  GRCORE_InFlightCharge moving{};
  ASSERT_EQ(grcore_charge_detach(w.ctx, 10, &moving), GRCORE_OK);
  GRCORE_InFlightCharge other{};
  std::thread([&] {
    charge = grcore_context_charge_external(w.ctx, 1);
    release = grcore_context_release_external(w.ctx, 1);
    detach = grcore_charge_detach(w.ctx, 1, &other);
    adopt = grcore_charge_adopt(w.ctx, &moving);
  }).join();
  EXPECT_EQ(charge, GRCORE_ERR_INVALID);
  EXPECT_EQ(release, GRCORE_ERR_INVALID);
  EXPECT_EQ(detach, GRCORE_ERR_INVALID);
  EXPECT_EQ(adopt, GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_memory_external(w.ctx), 90u);
  EXPECT_EQ(moving.bytes, 10u) << "still in flight";
  // drop runs on any thread.
  GRCORE_Result drop = GRCORE_ERR_INTERNAL;
  std::thread([&] { drop = grcore_charge_drop(&moving); }).join();
  EXPECT_EQ(drop, GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_in_flight(w.group), 0u);
  ASSERT_EQ(grcore_context_release_external(w.ctx, 90), GRCORE_OK);
}

TEST(Charge, AMovedChargeIsOnExactlyOnePayerAtEveryStep) {
  Pair p;
  uint64_t a0 = grcore_context_memory_in_use(p.a);
  uint64_t b0 = grcore_context_memory_in_use(p.b);
  uint64_t g0 = grcore_group_memory_in_use(p.group);
  auto payers = [&] {
    return (grcore_context_memory_in_use(p.a) - a0) + (grcore_context_memory_in_use(p.b) - b0) +
        (grcore_group_memory_in_use(p.group) - g0);
  };
  ASSERT_EQ(grcore_context_charge_external(p.a, 8192), GRCORE_OK);
  EXPECT_EQ(payers(), 8192u);
  GRCORE_InFlightCharge moving{};
  ASSERT_EQ(grcore_charge_detach(p.a, 8000, &moving), GRCORE_OK);
  EXPECT_EQ(moving.group, p.group);
  EXPECT_EQ(moving.bytes, 8000u);
  EXPECT_EQ(grcore_context_memory_external(p.a), 192u);
  EXPECT_EQ(grcore_group_memory_in_flight(p.group), 8000u);
  EXPECT_EQ(grcore_group_memory_in_use(p.group) - g0, 8000u) << "the group is the payer";
  EXPECT_EQ(payers(), 8192u);
  ASSERT_EQ(grcore_charge_adopt(p.b, &moving), GRCORE_OK);
  EXPECT_EQ(moving.group, nullptr);
  EXPECT_EQ(moving.bytes, 0u);
  EXPECT_EQ(grcore_context_memory_external(p.b), 8000u);
  EXPECT_EQ(grcore_context_memory_in_use(p.b) - b0, 8000u);
  EXPECT_EQ(grcore_group_memory_in_flight(p.group), 0u);
  EXPECT_EQ(grcore_group_memory_in_use(p.group), g0);
  EXPECT_EQ(payers(), 8192u);
  EXPECT_EQ(grcore_charge_adopt(p.b, &moving), GRCORE_ERR_INVALID) << "adopted once";
  EXPECT_EQ(grcore_charge_drop(&moving), GRCORE_ERR_INVALID) << "and settled";
  EXPECT_EQ(payers(), 8192u);
  EXPECT_EQ(grcore_charge_detach(p.a, 193, &moving), GRCORE_ERR_INVALID) << "past the charge";
  EXPECT_EQ(moving.group, nullptr) << "written only on success";
  ASSERT_EQ(grcore_context_release_external(p.a, 192), GRCORE_OK);
  ASSERT_EQ(grcore_context_release_external(p.b, 8000), GRCORE_OK);
  EXPECT_EQ(payers(), 0u);
}

TEST(Charge, AnAdoptionOverBudgetIsRefusedAndStaysInFlight) {
  Pair p;
  // Past the receiver's budget and its whole reserve.
  const uint64_t n = grcore_context_memory_reserve(p.b) + 50000;
  ASSERT_EQ(grcore_context_charge_external(p.a, n), GRCORE_OK);
  GRCORE_InFlightCharge moving{};
  ASSERT_EQ(grcore_charge_detach(p.a, n, &moving), GRCORE_OK);
  uint64_t b_base = grcore_context_memory_in_use(p.b);
  ASSERT_EQ(grcore_context_set_memory_bytes(p.b, b_base + 1000), GRCORE_OK);
  uint64_t refusals = grcore_context_memory_refusals(p.b);
  EXPECT_EQ(grcore_charge_adopt(p.b, &moving), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_context_memory_refusals(p.b), refusals + 1);
  EXPECT_EQ(moving.bytes, n) << "unchanged";
  EXPECT_EQ(moving.group, p.group);
  EXPECT_EQ(grcore_group_memory_in_flight(p.group), n);
  EXPECT_EQ(grcore_context_memory_in_use(p.b), b_base);
  EXPECT_EQ(grcore_group_destroy(p.group), GRCORE_ERR_INVALID) << "a charge is in flight";
  // Retried elsewhere: the sender takes it back.
  ASSERT_EQ(grcore_charge_adopt(p.a, &moving), GRCORE_OK);
  EXPECT_EQ(grcore_context_memory_external(p.a), n);
  ASSERT_EQ(grcore_context_release_external(p.a, n), GRCORE_OK);
}

TEST(Charge, ADetachIsNeverRefusedForTheGroupsBudget) {
  Pair p;
  ASSERT_EQ(grcore_context_charge_external(p.a, 1u << 20), GRCORE_OK);
  ASSERT_EQ(grcore_group_set_memory_limit(p.group, grcore_group_memory_in_use(p.group)),
      GRCORE_OK);
  uint64_t refusals = grcore_group_memory_refusals(p.group);
  GRCORE_InFlightCharge moving{};
  ASSERT_EQ(grcore_charge_detach(p.a, 1u << 20, &moving), GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_refusals(p.group), refusals) << "not even counted";
  ASSERT_EQ(grcore_charge_drop(&moving), GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_in_flight(p.group), 0u);
  ASSERT_EQ(grcore_group_set_memory_limit(p.group, GRCORE_UNLIMITED), GRCORE_OK);
}

TEST(Charge, AnotherGroupsContextCannotAdopt) {
  Pair p;
  RunWorld w;
  ASSERT_EQ(grcore_context_charge_external(p.a, 64), GRCORE_OK);
  GRCORE_InFlightCharge moving{};
  ASSERT_EQ(grcore_charge_detach(p.a, 64, &moving), GRCORE_OK);
  EXPECT_EQ(grcore_charge_adopt(w.ctx, &moving), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_memory_external(w.ctx), 0u);
  EXPECT_EQ(grcore_charge_adopt(p.b, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_charge_drop(nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_charge_detach(p.a, 0, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_memory_in_flight(nullptr), 0u);
  ASSERT_EQ(grcore_charge_drop(&moving), GRCORE_OK);
}

TEST(Charge, ADestroyedContextDropsItsExternalBytesWithItsMeter) {
  Pair p;
  GRCORE_Context * c;
  ASSERT_EQ(grcore_context_create(p.group, nullptr, &c), GRCORE_OK);
  ASSERT_EQ(grcore_context_charge_external(c, 12345), GRCORE_OK);
  EXPECT_EQ(grcore_context_destroy(c), GRCORE_OK);
  EXPECT_EQ(grcore_group_memory_in_flight(p.group), 0u);
}

TEST(Charge, AGroupIsNotDestroyedWhileAChargeIsInFlightEvenWithNoContextLeft) {
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  GRCORE_Context * c;
  ASSERT_EQ(grcore_context_create(g, nullptr, &c), GRCORE_OK);
  ASSERT_EQ(grcore_context_charge_external(c, 4096), GRCORE_OK);
  GRCORE_InFlightCharge moving{};
  ASSERT_EQ(grcore_charge_detach(c, 4096, &moving), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_ERR_INVALID) << "the in-flight bytes hold it";
  ASSERT_EQ(grcore_charge_drop(&moving), GRCORE_OK);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

/**
 * @file
 *
 * Shared byte regions (RC-10, b/region.h): reserved at their maximum so they
 * never move, grown with the length published after the bytes are usable,
 * charged to the group, counted by references, named by tokens.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/b/region.h>
#include <ghoti.io/runtime-core/b/shared.h>
#include <ghoti.io/runtime-core/b/snapshot.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

namespace {

size_t page() { return grcore_page_provider_default()->page_size; }

size_t pages_of(size_t bytes) { return (bytes + page() - 1) / page() * page(); }

/* A group with no context, destroyed at the end (which a live region refuses). */
struct Group {
  GRCORE_Group * g = nullptr;
  explicit Group(const GRCORE_PageProvider * pages = nullptr) {
    EXPECT_EQ(grcore_group_create(nullptr, pages, &g), GRCORE_OK);
  }
  ~Group() { EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK); }
};

bool all_zero(const unsigned char * p, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (p[i] != 0) {
      return false;
    }
  }
  return true;
}

/* Creates and releases one region, so that the group's list of regions (kept
 * until the group is destroyed) is already on its meter: after this, every
 * region's charge returns the meter exactly to where it was. */
void warm(GRCORE_Group * g) {
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(g, 1, 1, &r), GRCORE_OK);
  grcore_region_release(r);
}

struct Released {
  int calls = 0;
  void * base = nullptr;
};

void on_release(void * user, void * base) {
  auto * r = static_cast<Released *>(user);
  r->calls++;
  r->base = base;
}

} // namespace

TEST(Region, ItGrowsInPlaceAndEveryByteBelowTheLengthIsUsableAndZero) {
  Group g;
  warm(g.g);
  uint64_t base_use = grcore_group_memory_in_use(g.g);
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(g.g, 100, 1u << 20, &r), GRCORE_OK);
  auto * base = static_cast<unsigned char *>(grcore_region_data(r));
  ASSERT_NE(base, nullptr);
  EXPECT_EQ(grcore_region_length(r), 100u);
  EXPECT_EQ(grcore_region_max_length(r), 1u << 20);
  EXPECT_TRUE(all_zero(base, 100));
  std::memset(base, 0xAB, 100);
  EXPECT_EQ(grcore_group_region_bytes(g.g), pages_of(100));
  ASSERT_EQ(grcore_region_grow(r, 70000), GRCORE_OK);
  EXPECT_EQ(grcore_region_data(r), base) << "it never moves";
  EXPECT_EQ(grcore_region_length(r), 70000u);
  EXPECT_EQ(base[99], 0xAB);
  EXPECT_TRUE(all_zero(base + 100, 70000 - 100));
  std::memset(base + 100, 0xCD, 70000 - 100);
  EXPECT_EQ(grcore_group_region_bytes(g.g), pages_of(70000));
  EXPECT_GE(grcore_group_memory_in_use(g.g) - base_use, pages_of(70000))
      << "the bytes are on the group's meter";
  EXPECT_EQ(grcore_region_grow(r, 70000), GRCORE_OK) << "the same length is a no-op";
  EXPECT_EQ(grcore_region_grow(r, 69999), GRCORE_ERR_INVALID) << "it never shrinks";
  EXPECT_EQ(grcore_region_grow(r, (1u << 20) + 1), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_region_length(r), 70000u);
  ASSERT_EQ(grcore_region_grow(r, 1u << 20), GRCORE_OK);
  base[(1u << 20) - 1] = 1;
  EXPECT_EQ(grcore_region_create(g.g, 10, 5, &r), GRCORE_ERR_INVALID) << "max below length";
  EXPECT_EQ(grcore_region_create(g.g, 0, 0, &r), GRCORE_ERR_INVALID) << "max of 0";
  uint64_t live_use = grcore_group_memory_in_use(g.g);
  grcore_region_release(r);
  EXPECT_EQ(grcore_group_region_count(g.g), 0u);
  EXPECT_EQ(grcore_group_region_bytes(g.g), 0u);
  EXPECT_GE(live_use - grcore_group_memory_in_use(g.g), uint64_t{1u << 20});
  EXPECT_EQ(grcore_group_memory_in_use(g.g), base_use) << "uncharged, once";
}

TEST(Region, AZeroLengthRegionChargesNothingUntilItGrows) {
  Group g;
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(g.g, 0, 4 * page(), &r), GRCORE_OK);
  EXPECT_EQ(grcore_region_length(r), 0u);
  EXPECT_EQ(grcore_group_region_bytes(g.g), 0u);
  ASSERT_EQ(grcore_region_grow(r, 1), GRCORE_OK);
  EXPECT_EQ(grcore_group_region_bytes(g.g), page());
  grcore_region_release(r);
}

TEST(Region, TheGroupsLimitRefusesACreateAndAGrowAndChangesNothing) {
  Group g;
  uint64_t base_use = grcore_group_memory_in_use(g.g);
  ASSERT_EQ(grcore_group_set_memory_limit(g.g, base_use + 64 * 1024 + 4096), GRCORE_OK);
  GRCORE_Region * r = nullptr;
  EXPECT_EQ(grcore_region_create(g.g, 1u << 20, 1u << 20, &r), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_group_region_count(g.g), 0u);
  EXPECT_EQ(grcore_group_memory_in_use(g.g), base_use);
  EXPECT_GT(grcore_group_memory_refusals(g.g), 0u);
  ASSERT_EQ(grcore_region_create(g.g, page(), 1u << 20, &r), GRCORE_OK);
  uint64_t charged = grcore_group_region_bytes(g.g);
  EXPECT_EQ(grcore_region_grow(r, 1u << 20), GRCORE_ERR_LIMIT);
  EXPECT_EQ(grcore_region_length(r), page()) << "the length is unchanged";
  EXPECT_EQ(grcore_group_region_bytes(g.g), charged);
  ASSERT_EQ(grcore_group_set_memory_limit(g.g, GRCORE_UNLIMITED), GRCORE_OK);
  EXPECT_EQ(grcore_region_grow(r, 1u << 20), GRCORE_OK) << "control";
  grcore_region_release(r);
}

TEST(Region, ReferencesTheLastOneReleasesAndTheGroupWaitsForIt) {
  GRCORE_Group * g = nullptr;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(g, 4096, 4096, &r), GRCORE_OK);
  ASSERT_EQ(grcore_region_retain(r), GRCORE_OK);
  grcore_region_release(r);
  EXPECT_EQ(grcore_group_region_count(g), 1u) << "one reference is left";
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_ERR_INVALID) << "a region lives";
  grcore_region_release(r);
  EXPECT_EQ(grcore_group_region_count(g), 0u);
  EXPECT_EQ(grcore_region_retain(nullptr), GRCORE_ERR_INVALID);
  grcore_region_release(nullptr);
  EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
}

TEST(Region, ATokenNamesALiveRegionOfItsGroupAndNothingElse) {
  Group g;
  Group other;
  GRCORE_Region * a = nullptr;
  GRCORE_Region * b = nullptr;
  ASSERT_EQ(grcore_region_create(g.g, 8, 8, &a), GRCORE_OK);
  ASSERT_EQ(grcore_region_create(g.g, 8, 8, &b), GRCORE_OK);
  GRCORE_RegionToken ta = grcore_region_token(a);
  GRCORE_RegionToken tb = grcore_region_token(b);
  EXPECT_NE(ta.id, 0u);
  EXPECT_NE(ta.id, tb.id);
  GRCORE_Region * found = nullptr;
  ASSERT_EQ(grcore_region_from_token(g.g, tb, &found), GRCORE_OK);
  EXPECT_EQ(found, b);
  grcore_region_release(found);  // the reference from_token took
  EXPECT_EQ(grcore_group_region_count(g.g), 2u);
  EXPECT_EQ(grcore_region_from_token(other.g, ta, &found), GRCORE_ERR_INVALID)
      << "another group's token";
  EXPECT_EQ(grcore_region_from_token(g.g, GRCORE_RegionToken{0}, &found), GRCORE_ERR_INVALID);
  grcore_region_release(a);
  EXPECT_EQ(grcore_region_from_token(g.g, ta, &found), GRCORE_ERR_INVALID)
      << "a released region's token is stale";
  // A new region never takes an old id.
  GRCORE_Region * c = nullptr;
  ASSERT_EQ(grcore_region_create(g.g, 8, 8, &c), GRCORE_OK);
  EXPECT_NE(grcore_region_token(c).id, ta.id);
  EXPECT_NE(grcore_region_token(c).id, tb.id);
  EXPECT_EQ(grcore_region_token(nullptr).id, 0u);
  grcore_region_release(b);
  grcore_region_release(c);
}

TEST(Region, AnExternalRegionIsTheHostsMemoryUnchargedAndReleasedOnce) {
  Group g;
  alignas(8) static unsigned char memory[4096];
  Released rel;
  warm(g.g);
  uint64_t base_use = grcore_group_memory_in_use(g.g);
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create_external(g.g, memory, 100, sizeof memory, on_release,
                &rel, &r), GRCORE_OK);
  uint64_t use = grcore_group_memory_in_use(g.g);
  EXPECT_LT(use - base_use, 1024u) << "the record only: the host's bytes are not charged";
  EXPECT_EQ(grcore_region_data(r), memory);
  EXPECT_EQ(grcore_group_region_bytes(g.g), 0u) << "nothing charged";
  ASSERT_EQ(grcore_region_grow(r, 4000), GRCORE_OK);
  EXPECT_EQ(grcore_region_length(r), 4000u);
  EXPECT_EQ(grcore_group_memory_in_use(g.g), use) << "a grow charges nothing";
  EXPECT_EQ(grcore_region_grow(r, 4097), GRCORE_ERR_LIMIT);
  ASSERT_EQ(grcore_region_retain(r), GRCORE_OK);
  grcore_region_release(r);
  EXPECT_EQ(rel.calls, 0);
  grcore_region_release(r);
  EXPECT_EQ(rel.calls, 1);
  EXPECT_EQ(rel.base, memory);
  EXPECT_EQ(grcore_group_memory_in_use(g.g), base_use) << "the record is freed, nothing else";
  EXPECT_EQ(grcore_region_create_external(g.g, memory + 1, 0, 8, nullptr, nullptr, &r),
      GRCORE_ERR_INVALID) << "unaligned";
  EXPECT_EQ(grcore_region_create_external(g.g, nullptr, 0, 8, nullptr, nullptr, &r),
      GRCORE_ERR_INVALID);
}

TEST(Region, AContextAttachesOnceDetachesAndItsDestroyGivesItsReferenceBack) {
  RunWorld w;
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(w.group, 16, 16, &r), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(w.ctx, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_region_attach(w.ctx, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_region_count(w.ctx), 1u) << "attaching twice is one membership";
  ASSERT_EQ(grcore_context_region_detach(w.ctx, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_region_detach(w.ctx, r), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_region_count(w.group), 1u) << "the host's reference keeps it";
  // Membership holds a reference: the host may let go first.
  ASSERT_EQ(grcore_context_region_attach(w.ctx, r), GRCORE_OK);
  grcore_region_release(r);
  EXPECT_EQ(grcore_group_region_count(w.group), 1u);
  ASSERT_EQ(grcore_context_destroy(w.ctx), GRCORE_OK);
  w.ctx = nullptr;
  EXPECT_EQ(grcore_group_region_count(w.group), 0u) << "destroy detached it";
}

TEST(Region, AnotherGroupsRegionAndAnotherThreadAreRefused) {
  RunWorld w;
  Group other;
  GRCORE_Region * foreign = nullptr;
  ASSERT_EQ(grcore_region_create(other.g, 8, 8, &foreign), GRCORE_OK);
  EXPECT_EQ(grcore_context_region_attach(w.ctx, foreign), GRCORE_ERR_INVALID);
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(w.group, 8, 8, &r), GRCORE_OK);
  GRCORE_Result attach = GRCORE_OK;
  std::thread([&] { attach = grcore_context_region_attach(w.ctx, r); }).join();
  EXPECT_EQ(attach, GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_region_count(w.ctx), 0u);
  EXPECT_EQ(grcore_context_region_attach(nullptr, r), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_region_attach(w.ctx, nullptr), GRCORE_ERR_INVALID);
  grcore_region_release(foreign);
  grcore_region_release(r);
}

TEST(Region, ASnapshotAndARestoreAreRefusedWhileOneIsAttached) {
  RunWorld w;
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(w.group, 8, 8, &r), GRCORE_OK);
  GRCORE_Snapshot * snap = nullptr;
  ASSERT_EQ(grcore_context_snapshot(w.ctx, nullptr, &snap), GRCORE_OK) << "control";
  ASSERT_EQ(grcore_context_region_attach(w.ctx, r), GRCORE_OK);
  GRCORE_Snapshot * refused = nullptr;
  EXPECT_EQ(grcore_context_snapshot(w.ctx, nullptr, &refused), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_restore(w.ctx, snap, nullptr), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_context_region_detach(w.ctx, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_restore(w.ctx, snap, nullptr), GRCORE_OK) << "control";
  grcore_snapshot_release(snap);
  grcore_region_release(r);
}

TEST(Region, AHostsOwnProviderMapsTheWholeMaximumAndChargesOnlyTheLength) {
  FakePages pages;
  {
    Group g(&pages.vtable);
    GRCORE_Region * r = nullptr;
    ASSERT_EQ(grcore_region_create(g.g, page(), 16 * page(), &r), GRCORE_OK);
    EXPECT_EQ(pages.live, 1);
    EXPECT_EQ(grcore_group_region_bytes(g.g), page());
    ASSERT_EQ(grcore_region_grow(r, 16 * page()), GRCORE_OK);
    EXPECT_EQ(pages.live, 1) << "no new mapping";
    EXPECT_EQ(grcore_group_region_bytes(g.g), 16 * page());
    grcore_region_release(r);
    EXPECT_EQ(pages.live, 0);
    pages.fail = true;
    uint64_t use = grcore_group_memory_in_use(g.g);
    EXPECT_EQ(grcore_region_create(g.g, page(), page(), &r), GRCORE_ERR_OOM);
    EXPECT_EQ(grcore_group_memory_in_use(g.g), use) << "nothing charged";
    EXPECT_EQ(grcore_group_region_count(g.g), 0u);
    pages.fail = false;
  }
}

TEST(Region, AReaderAtTheBoundaryWhileAnotherThreadGrowsNeverTouchesAnUnusableByte) {
  Group g;
  GRCORE_Region * r = nullptr;
  constexpr size_t kMax = 4u << 20;
  ASSERT_EQ(grcore_region_create(g.g, 1, kMax, &r), GRCORE_OK);
  auto * base = static_cast<unsigned char *>(grcore_region_data(r));
  std::atomic<bool> done{false};
  uint64_t reads = 0;
  bool nonzero = false;
  std::thread reader([&] {
    while (!done.load(std::memory_order_acquire)) {
      size_t len = grcore_region_length(r);
      // The last byte the length covers: usable, and still zero (nothing
      // writes the region in this test).
      unsigned char last = __atomic_load_n(base + len - 1, __ATOMIC_RELAXED);
      nonzero = nonzero || last != 0;
      reads++;
    }
  });
  // Two growers race for the same steps; each step is taken once.
  auto grow = [&] {
    for (size_t len = 2; len <= kMax; len += 4093) {
      // The other grower may have passed `len` already: that is a shrink,
      // refused with the length left where it is.
      GRCORE_Result res = grcore_region_grow(r, len);
      EXPECT_TRUE(res == GRCORE_OK || (res == GRCORE_ERR_INVALID && grcore_region_length(r) > len))
          << len;
    }
  };
  std::thread g1(grow);
  std::thread g2(grow);
  g1.join();
  g2.join();
  done.store(true, std::memory_order_release);
  reader.join();
  EXPECT_FALSE(nonzero);
  EXPECT_GT(reads, 0u);
  EXPECT_EQ(grcore_group_region_bytes(g.g), pages_of(grcore_region_length(r)));
  grcore_region_release(r);
}

TEST(Region, EveryAllocationFailureOfCreateIsOomLeavesNothingAndChargesNothing) {
  bool succeeded = false;
  int failures = 0;
  for (long n = 1; n < 20 && !succeeded; n++) {
    TrackingAllocator t;
    GRCORE_Group * g;
    ASSERT_EQ(grcore_group_create(t.get(), nullptr, &g), GRCORE_OK);
    uint64_t use = grcore_group_memory_in_use(g);
    t.fail_at = t.calls + n;
    GRCORE_Region * r = reinterpret_cast<GRCORE_Region *>(1);
    GRCORE_Result res = grcore_region_create(g, 3 * page(), 8 * page(), &r);
    if (res == GRCORE_OK) {
      succeeded = true;
      grcore_region_release(r);
    } else {
      failures++;
      EXPECT_EQ(res, GRCORE_ERR_OOM) << "n=" << n;
      EXPECT_EQ(r, reinterpret_cast<GRCORE_Region *>(1)) << "n=" << n;
      EXPECT_EQ(grcore_group_memory_in_use(g), use) << "n=" << n;
    }
    EXPECT_EQ(grcore_group_region_count(g), 0u) << "n=" << n;
    EXPECT_EQ(grcore_group_region_bytes(g), 0u) << "n=" << n;
    EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
    EXPECT_EQ(t.live, 0) << "n=" << n;
  }
  EXPECT_TRUE(succeeded);
  EXPECT_GE(failures, 2); // the record, and the group's list
}

TEST(Region, AnExternalRegionWhoseCreateFailsIsNotReleased) {
  alignas(8) static unsigned char memory[64];
  bool succeeded = false;
  for (long n = 1; n < 20 && !succeeded; n++) {
    TrackingAllocator t;
    GRCORE_Group * g;
    ASSERT_EQ(grcore_group_create(t.get(), nullptr, &g), GRCORE_OK);
    t.fail_at = t.calls + n;
    Released rel;
    GRCORE_Region * r = nullptr;
    GRCORE_Result res = grcore_region_create_external(g, memory, 0, sizeof memory,
        on_release, &rel, &r);
    if (res == GRCORE_OK) {
      succeeded = true;
      grcore_region_release(r);
      EXPECT_EQ(rel.calls, 1);
    } else {
      EXPECT_EQ(res, GRCORE_ERR_OOM) << "n=" << n;
      EXPECT_EQ(rel.calls, 0) << "the memory is still the host's, n=" << n;
    }
    EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
    EXPECT_EQ(t.live, 0) << "n=" << n;
  }
  EXPECT_TRUE(succeeded);
}

TEST(Region, EveryAllocationFailureOfAttachIsRefusedAndTakesNoReference) {
  bool succeeded = false;
  for (long n = 1; n < 20 && !succeeded; n++) {
    TrackingAllocator t;
    GRCORE_Group * g;
    ASSERT_EQ(grcore_group_create(t.get(), nullptr, &g), GRCORE_OK);
    GRCORE_Context * c;
    ASSERT_EQ(grcore_context_create(g, nullptr, &c), GRCORE_OK);
    GRCORE_Region * r;
    ASSERT_EQ(grcore_region_create(g, 8, 8, &r), GRCORE_OK);
    t.fail_at = t.calls + n;
    GRCORE_Result res = grcore_context_region_attach(c, r);
    t.fail_at = 0;
    if (res == GRCORE_OK) {
      succeeded = true;
    } else {
      EXPECT_EQ(res, GRCORE_ERR_OOM) << "n=" << n;
      EXPECT_EQ(grcore_context_region_count(c), 0u);
    }
    grcore_region_release(r);
    EXPECT_EQ(grcore_group_region_count(g), succeeded ? 1u : 0u)
        << "only a membership holds a reference, n=" << n;
    EXPECT_EQ(grcore_context_destroy(c), GRCORE_OK);
    EXPECT_EQ(grcore_group_region_count(g), 0u);
    EXPECT_EQ(grcore_group_destroy(g), GRCORE_OK);
    EXPECT_EQ(t.live, 0) << "n=" << n;
  }
  EXPECT_TRUE(succeeded);
}

namespace {

/* A host's region pages over the default provider's reserve and commit
 * (mmap PROT_NONE, then mprotect), counting what it was asked for. */
struct HostRegionPages {
  GRCORE_RegionPages ops{};
  int reservations = 0;  // live
  size_t committed = 0;  // bytes asked for, in total
  bool fail_commit = false;
  HostRegionPages() {
    ops.ctx = this;
    ops.reserve = [](void * ctx, size_t size) -> void * {
      auto * h = static_cast<HostRegionPages *>(ctx);
      const GRCORE_RegionPages * d = default_pages();
      void * p = d->reserve(d->ctx, size);
      h->reservations += p != nullptr;
      return p;
    };
    ops.commit = [](void * ctx, void * ptr, size_t size) -> bool {
      auto * h = static_cast<HostRegionPages *>(ctx);
      if (h->fail_commit) {
        return false;
      }
      h->committed += size;
      const GRCORE_RegionPages * d = default_pages();
      return d->commit(d->ctx, ptr, size);
    };
    ops.release = [](void * ctx, void * ptr, size_t size) {
      auto * h = static_cast<HostRegionPages *>(ctx);
      h->reservations--;
      const GRCORE_RegionPages * d = default_pages();
      d->release(d->ctx, ptr, size);
    };
  }
  /* The host's backing: whole mappings from the default provider, already
   * readable, writable and zero, so commit has nothing left to do. A real
   * host reserves address space and commits it; what this test checks is
   * that core calls these, and charges only what it committed. */
  static const GRCORE_RegionPages * default_pages() {
    static const GRCORE_RegionPages backing = {
        nullptr,
        [](void *, size_t size) -> void * {
          const GRCORE_PageProvider * p = grcore_page_provider_default();
          return p->map(p->ctx, size);
        },
        [](void *, void * ptr, size_t size) -> bool { return ptr != nullptr && size != 0; },
        [](void *, void * ptr, size_t size) {
          const GRCORE_PageProvider * p = grcore_page_provider_default();
          p->unmap(p->ctx, ptr, size);
        }};
    return &backing;
  }
};

} // namespace

TEST(Region, AHostsRegionPagesReserveTheMaximumAndCommitOnlyAsItGrows) {
  FakePages pages;
  HostRegionPages host;
  Group g(&pages.vtable);
  ASSERT_EQ(grcore_group_set_region_pages(g.g, &host.ops), GRCORE_OK);
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(g.g, page() + 1, 64 * page(), &r), GRCORE_OK);
  EXPECT_EQ(pages.live, 0) << "nothing mapped whole through the provider";
  EXPECT_EQ(host.reservations, 1);
  EXPECT_EQ(host.committed, 2 * page()) << "the length, in whole pages";
  EXPECT_EQ(grcore_group_region_bytes(g.g), 2 * page());
  auto * base = static_cast<unsigned char *>(grcore_region_data(r));
  base[page()] = 7;
  ASSERT_EQ(grcore_region_grow(r, 5 * page()), GRCORE_OK);
  EXPECT_EQ(host.committed, 5 * page()) << "only the new pages";
  EXPECT_EQ(grcore_group_region_bytes(g.g), 5 * page()) << "the charge follows";
  EXPECT_EQ(base[page()], 7);
  base[5 * page() - 1] = 1;
  host.fail_commit = true;
  EXPECT_EQ(grcore_region_grow(r, 6 * page()), GRCORE_ERR_OOM);
  EXPECT_EQ(grcore_region_length(r), 5 * page()) << "unchanged";
  EXPECT_EQ(grcore_group_region_bytes(g.g), 5 * page()) << "nothing charged";
  host.fail_commit = false;
  EXPECT_EQ(grcore_group_set_region_pages(g.g, nullptr), GRCORE_ERR_INVALID)
      << "not while a region lives";
  grcore_region_release(r);
  EXPECT_EQ(host.reservations, 0) << "released through the host's pages";
  EXPECT_EQ(grcore_group_region_bytes(g.g), 0u);
  // NULL puts back the group's default: for a host's provider, map whole.
  ASSERT_EQ(grcore_group_set_region_pages(g.g, nullptr), GRCORE_OK);
  ASSERT_EQ(grcore_region_create(g.g, 1, 4 * page(), &r), GRCORE_OK);
  EXPECT_EQ(pages.live, 1);
  EXPECT_EQ(host.reservations, 0);
  grcore_region_release(r);
  EXPECT_EQ(pages.live, 0);
}

TEST(Region, RegionPagesWithAMissingMemberAreRefused) {
  Group g;
  HostRegionPages host;
  GRCORE_RegionPages partial = host.ops;
  partial.commit = nullptr;
  EXPECT_EQ(grcore_group_set_region_pages(g.g, &partial), GRCORE_ERR_INVALID);
  partial = host.ops;
  partial.reserve = nullptr;
  EXPECT_EQ(grcore_group_set_region_pages(g.g, &partial), GRCORE_ERR_INVALID);
  partial = host.ops;
  partial.release = nullptr;
  EXPECT_EQ(grcore_group_set_region_pages(g.g, &partial), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_group_set_region_pages(nullptr, &host.ops), GRCORE_ERR_INVALID);
  // The default group still reserves with its built-in pages.
  GRCORE_Region * r = nullptr;
  ASSERT_EQ(grcore_region_create(g.g, 1, 1u << 20, &r), GRCORE_OK);
  EXPECT_EQ(host.reservations, 0);
  grcore_region_release(r);
}

namespace {

/* Two threads that meet once a round. The one that gives the signal is ahead
 * by the time the signal takes to arrive, which differs by machine, so each
 * also waits a little, by a length that changes from round to round: some
 * rounds then bring the two together within a few instructions. */
struct Rounds {
  std::atomic<uint32_t> go{0};
  std::atomic<uint32_t> done{0};

  static void until(const std::atomic<uint32_t> & at, uint32_t value) {
    for (int spins = 0; at.load(std::memory_order_acquire) != value; spins++) {
      if (spins > 2000) {
        std::this_thread::yield(); // fewer processors than threads
      }
    }
  }

  static void pause(uint32_t steps) {
    volatile uint32_t left = steps;
    while (left != 0) {
      left = left - 1;
    }
  }

  /* Runs `a` here and `b` on another thread, each once a round, then `judge`,
   * which says whether to go on. */
  template <class A, class B, class J>
  void run(uint32_t rounds, A a, B b, J judge) {
    std::atomic<bool> stop{false};
    std::thread other([&] {
      for (uint32_t i = 1;; i++) {
        until(go, i);
        if (stop.load(std::memory_order_acquire)) {
          return;
        }
        pause(i / 64 % 8);
        b(i);
        done.store(i, std::memory_order_release);
      }
    });
    uint32_t i = 1;
    for (bool more = true; more && i <= rounds; i++) {
      go.store(i, std::memory_order_release);
      pause(i % 64);
      a(i);
      until(done, i);
      more = judge(i);
    }
    stop.store(true, std::memory_order_release);
    go.store(i, std::memory_order_release);
    other.join();
  }
};

constexpr uint32_t kLitmusRounds = 200000;
/* How many times the order test runs those rounds, each with new threads. */
constexpr int kEpisodes = 128;

/* Whether this machine, in this harness, lets two relaxed stores be passed by
 * the loads after them: what the test below must be able to see. */
bool shows_store_buffering() {
  alignas(64) static uint32_t x;
  alignas(64) static uint32_t y;
  uint32_t saw_x = 0;
  uint32_t saw_y = 0;
  bool seen = false;
  x = y = 0;
  Rounds rounds;
  rounds.run(
      kLitmusRounds,
      [&](uint32_t i) {
        __atomic_store_n(&y, i, __ATOMIC_RELAXED);
        saw_x = __atomic_load_n(&x, __ATOMIC_RELAXED);
      },
      [&](uint32_t i) {
        __atomic_store_n(&x, i, __ATOMIC_RELAXED);
        saw_y = __atomic_load_n(&y, __ATOMIC_RELAXED);
      },
      [&](uint32_t i) {
        seen = saw_x != i && saw_y != i;
        return !seen;
      });
  return seen;
}

/* Whether this platform breaks its own guarantee: two sequentially consistent
 * stores, each passed by the load after it. Hardware does not; user-mode
 * emulation of a weakly ordered target on a strongly ordered one can. */
bool breaks_sequential_consistency() {
  alignas(64) static std::atomic<uint32_t> x;
  alignas(64) static std::atomic<uint32_t> y;
  uint32_t saw_x = 0;
  uint32_t saw_y = 0;
  bool seen = false;
  for (int episode = 0; episode < kEpisodes && !seen; episode++) {
    x = 0;
    y = 0;
    Rounds rounds;
    rounds.run(
        kLitmusRounds,
        [&](uint32_t i) {
          y.store(i);
          saw_x = x.load();
        },
        [&](uint32_t i) {
          x.store(i);
          saw_y = y.load();
        },
        [&](uint32_t i) {
          seen = saw_x != i && saw_y != i;
          return !seen;
        });
  }
  return seen;
}

} // namespace

TEST(Region, GrowthIsInOneOrderWithTheSharedAtomics) {
  // Store buffering: A grows a region, then loads x; B stores x, then reads
  // the length. In one total order the first of the two stores is seen by the
  // other thread's read, so "A read the old x and B read the old length" never
  // happens.
  //
  // No weaker order planted in region.c fails here on x86-64, where the grow's
  // locked instructions order it anyway. On arm64 the defect this sees is a
  // relaxed load in grcore_region_length_seq_cst.
  // How often the reordering shows depends on where the two threads land, so
  // the rounds are split into episodes, each with a thread of its own. On a
  // 4-core arm64 host one episode sees the relaxed load about one time in six.
  Group g;
  std::vector<uint64_t> memory(kLitmusRounds / 8 + 1);
  GRCORE_Region * words = nullptr;
  ASSERT_EQ(grcore_region_create(g.g, 4, 4, &words), GRCORE_OK);
  auto * x = static_cast<uint32_t *>(grcore_region_data(words));
  uint32_t both_old = 0;
  uint32_t wrong = 0;
  for (int episode = 0; episode < kEpisodes && both_old == 0 && wrong == 0; episode++) {
    GRCORE_Region * grown = nullptr;
    ASSERT_EQ(grcore_region_create_external(g.g, memory.data(), 0, kLitmusRounds,
                  nullptr, nullptr, &grown), GRCORE_OK);
    grcore_shared_atomic_store_u32(x, 0);
    uint32_t saw_x = 0;
    size_t saw_length = 0;
    Rounds rounds;
    rounds.run(
        kLitmusRounds,
        [&](uint32_t i) {
          wrong += grcore_region_grow(grown, i) != GRCORE_OK;
          saw_x = grcore_shared_atomic_load_u32(x);
        },
        [&](uint32_t i) {
          grcore_shared_atomic_store_u32(x, i);
          saw_length = grcore_region_length_seq_cst(grown);
        },
        [&](uint32_t i) {
          wrong += saw_x + 1 < i || saw_x > i || saw_length + 1 < i || saw_length > i;
          both_old += saw_x != i && saw_length != i;
          return true;
        });
    EXPECT_EQ(grcore_region_length_seq_cst(grown), kLitmusRounds);
    grcore_region_release(grown);
  }
  if (both_old != 0 && wrong == 0 && breaks_sequential_consistency()) {
    grcore_region_release(words);
    GTEST_SKIP() << "this platform does not keep its own sequentially "
                    "consistent store ahead of the load after it, so the rounds "
                    "cannot judge the library's";
  }
  EXPECT_EQ(both_old, 0u);
  EXPECT_EQ(wrong, 0u);
  EXPECT_EQ(grcore_region_length_seq_cst(nullptr), 0u);
  grcore_region_release(words);
  if (!HasFailure() && !shows_store_buffering()) {
    GTEST_SKIP() << "this machine never reordered an unordered store and load, "
                    "so the rounds above prove nothing about the order";
  }
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

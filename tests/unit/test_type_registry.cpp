/**
 * @file
 *
 * Sealed, process-level type registries (RC-8, b/typereg.h): identity is
 * (registry id, generation, name, version), a replaced registry's types do
 * not match the old ones, and a context's pins are released last.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include <ghoti.io/runtime-core/b/typereg.h>

#include <algorithm>
#include <set>
#include <thread>
#include <vector>

namespace {

/* A descriptor: the header and a table of one member. */
struct Desc {
  GRCORE_HostType header;
  size_t table_size;
  void * op;
};

Desc make(const char * name, uint32_t version, uint32_t slots = 0, bool thread_safe = true) {
  Desc d{GRCORE_HOST_TYPE_INIT(name, version), sizeof(void *), nullptr};
  d.header.slot_count = slots;
  d.header.flags = thread_safe ? GRCORE_HOST_TYPE_THREAD_SAFE : 0u;
  return d;
}

const uint32_t kOps[] = {1, 2, 3};

GRCORE_TypeRegistry * sealed_with(const std::vector<Desc *> & types,
    const GRCORE_Allocator * a = nullptr) {
  GRCORE_TypeRegistry * r = nullptr;
  EXPECT_EQ(grcore_type_registry_create(a, &r), GRCORE_OK);
  for (Desc * d : types) {
    EXPECT_EQ(grcore_type_registry_add(r, &d->header, kOps, 3, nullptr, nullptr), GRCORE_OK);
  }
  EXPECT_EQ(grcore_type_registry_seal(r), GRCORE_OK);
  return r;
}

GRCORE_TypeIdentity id_of(const GRCORE_RegisteredType * t) {
  GRCORE_TypeIdentity id{};
  EXPECT_EQ(grcore_registered_type_identity(t, &id), GRCORE_OK);
  return id;
}

} // namespace

TEST(Registry, ATypeIsFoundByNameAndVersionAndKnowsItsRegistrant) {
  Desc point = make("point", 1, 2);
  Desc point2 = make("point", 2, 3);
  int module = 0;
  GRCORE_TypeRegistry * r = nullptr;
  ASSERT_EQ(grcore_type_registry_create(nullptr, &r), GRCORE_OK);
  EXPECT_FALSE(grcore_type_registry_sealed(r));
  EXPECT_EQ(grcore_type_registry_generation(r), 1u);
  EXPECT_NE(grcore_type_registry_id(r), 0u);
  const GRCORE_RegisteredType * t1 = nullptr;
  ASSERT_EQ(grcore_type_registry_add(r, &point.header, kOps, 3, &module, &t1), GRCORE_OK);
  ASSERT_EQ(grcore_type_registry_add(r, &point2.header, kOps, 2, &module, nullptr), GRCORE_OK);
  Desc dup = make("point", 1, 9);
  EXPECT_EQ(grcore_type_registry_add(r, &dup.header, kOps, 3, nullptr, nullptr), GRCORE_ERR_INVALID)
      << "a name and version already in it";
  Desc bad = make("9lives", 1);
  EXPECT_EQ(grcore_type_registry_add(r, &bad.header, kOps, 3, nullptr, nullptr), GRCORE_ERR_INVALID);
  const uint32_t twice[] = {1, 1};
  Desc ok = make("ok", 1);
  EXPECT_EQ(grcore_type_registry_add(r, &ok.header, twice, 2, nullptr, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_type_registry_count(r), 2u);
  EXPECT_EQ(grcore_type_registry_find(r, "point", 1), t1);
  EXPECT_EQ(grcore_type_registry_find(r, "point", 3), nullptr);
  EXPECT_EQ(grcore_registered_type_descriptor(t1), &point.header) << "referenced, not copied";
  EXPECT_EQ(grcore_registered_type_module(t1), &module);
  EXPECT_EQ(grcore_registered_type_registry(t1), r);
  uint64_t hash = 0;
  ASSERT_EQ(grcore_host_type_hash(&point.header, kOps, 3, &hash), GRCORE_OK);
  EXPECT_EQ(grcore_registered_type_hash(t1), hash);
  ASSERT_EQ(grcore_type_registry_seal(r), GRCORE_OK);
  ASSERT_EQ(grcore_type_registry_seal(r), GRCORE_OK);
  EXPECT_TRUE(grcore_type_registry_sealed(r));
  EXPECT_EQ(grcore_type_registry_add(r, &ok.header, kOps, 3, nullptr, nullptr), GRCORE_ERR_INVALID)
      << "sealed";
  grcore_type_registry_release(r);
}

TEST(Registry, ANameCopiedSoTheIdentityOutlivesTheHostsString) {
  char name[] = "shape";
  Desc d = make(name, 1);
  GRCORE_TypeRegistry * r = sealed_with({&d});
  name[0] = 'X';
  const GRCORE_RegisteredType * t = grcore_type_registry_find(r, "shape", 1);
  ASSERT_NE(t, nullptr);
  EXPECT_STREQ(id_of(t).name, "shape");
  grcore_type_registry_release(r);
}

TEST(Registry, TwoRegistriesWithOneNameAndVersionDefineTwoTypes) {
  Desc a = make("point", 1, 2);
  Desc b = make("point", 1, 2);
  GRCORE_TypeRegistry * ra = sealed_with({&a});
  GRCORE_TypeRegistry * rb = sealed_with({&b});
  EXPECT_NE(grcore_type_registry_id(ra), grcore_type_registry_id(rb));
  GRCORE_TypeIdentity ia = id_of(grcore_type_registry_find(ra, "point", 1));
  GRCORE_TypeIdentity ib = id_of(grcore_type_registry_find(rb, "point", 1));
  EXPECT_FALSE(grcore_type_identity_equal(&ia, &ib));
  GRCORE_TypeIdentity again = id_of(grcore_type_registry_find(ra, "point", 1));
  EXPECT_TRUE(grcore_type_identity_equal(&ia, &again));
  // Each member counts.
  GRCORE_TypeIdentity v = ia;
  v.version = 2;
  EXPECT_FALSE(grcore_type_identity_equal(&ia, &v));
  v = ia;
  v.generation++;
  EXPECT_FALSE(grcore_type_identity_equal(&ia, &v));
  v = ia;
  v.name = "pointy";
  EXPECT_FALSE(grcore_type_identity_equal(&ia, &v));
  EXPECT_FALSE(grcore_type_identity_equal(&ia, nullptr));
  // Both attach to one context: the same name and version, the same hash.
  RunWorld w;
  ASSERT_EQ(grcore_context_registry_attach(w.ctx, ra), GRCORE_OK);
  ASSERT_EQ(grcore_context_registry_attach(w.ctx, rb), GRCORE_OK);
  EXPECT_EQ(grcore_context_registry_find(w.ctx, "point", 1),
      grcore_type_registry_find(ra, "point", 1)) << "in attach order";
  grcore_type_registry_release(ra);
  grcore_type_registry_release(rb);
}

TEST(Registry, ANameAndVersionWithAnotherHashIsRefusedInOneContext) {
  Desc a = make("point", 1, 2);
  Desc b = make("point", 1, 3); // another slot count: another hash
  GRCORE_TypeRegistry * ra = sealed_with({&a});
  GRCORE_TypeRegistry * rb = sealed_with({&b});
  RunWorld w;
  ASSERT_EQ(grcore_context_registry_attach(w.ctx, ra), GRCORE_OK);
  EXPECT_EQ(grcore_context_registry_attach(w.ctx, rb), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_registry_count(w.ctx), 1u);
  RunWorld other;
  EXPECT_EQ(grcore_context_registry_attach(other.ctx, rb), GRCORE_OK) << "alone it is fine";
  grcore_type_registry_release(ra);
  grcore_type_registry_release(rb);
}

TEST(Registry, AReplacementHasTheSameIdTheNextGenerationAndOldCachesMiss) {
  Desc d = make("point", 1, 2);
  GRCORE_TypeRegistry * old = sealed_with({&d});
  GRCORE_TypeIdentity cached = id_of(grcore_type_registry_find(old, "point", 1));
  GRCORE_TypeRegistry * next = nullptr;
  ASSERT_EQ(grcore_type_registry_next_generation(old, &next), GRCORE_OK);
  EXPECT_EQ(grcore_type_registry_id(next), grcore_type_registry_id(old));
  EXPECT_EQ(grcore_type_registry_generation(next), 2u);
  EXPECT_FALSE(grcore_type_registry_sealed(next));
  EXPECT_EQ(grcore_type_registry_count(next), 0u) << "filled afresh";
  ASSERT_EQ(grcore_type_registry_add(next, &d.header, kOps, 3, nullptr, nullptr), GRCORE_OK);
  ASSERT_EQ(grcore_type_registry_seal(next), GRCORE_OK);
  GRCORE_TypeIdentity fresh = id_of(grcore_type_registry_find(next, "point", 1));
  EXPECT_FALSE(grcore_type_identity_equal(&cached, &fresh)) << "a stale cache misses";
  EXPECT_EQ(fresh.registry, cached.registry);
  // The old one is untouched and still usable by whoever holds it.
  EXPECT_EQ(grcore_type_registry_generation(old), 1u);
  EXPECT_NE(grcore_type_registry_find(old, "point", 1), nullptr);
  GRCORE_TypeRegistry * third = nullptr;
  ASSERT_EQ(grcore_type_registry_next_generation(next, &third), GRCORE_OK);
  EXPECT_EQ(grcore_type_registry_generation(third), 3u);
  grcore_type_registry_release(third);
  grcore_type_registry_release(next);
  grcore_type_registry_release(old);
}

TEST(Registry, OnlyASealedRegistryAttachesAndAttachingTwiceIsOnce) {
  Desc d = make("point", 1);
  GRCORE_TypeRegistry * r = nullptr;
  ASSERT_EQ(grcore_type_registry_create(nullptr, &r), GRCORE_OK);
  ASSERT_EQ(grcore_type_registry_add(r, &d.header, kOps, 3, nullptr, nullptr), GRCORE_OK);
  RunWorld w;
  EXPECT_EQ(grcore_context_registry_attach(w.ctx, r), GRCORE_ERR_INVALID) << "unsealed";
  ASSERT_EQ(grcore_type_registry_seal(r), GRCORE_OK);
  ASSERT_EQ(grcore_context_registry_attach(w.ctx, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_registry_attach(w.ctx, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_registry_count(w.ctx), 1u);
  ASSERT_EQ(grcore_context_registry_detach(w.ctx, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_registry_detach(w.ctx, r), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_registry_count(w.ctx), 0u);
  GRCORE_Result other = GRCORE_OK;
  std::thread([&] { other = grcore_context_registry_attach(w.ctx, r); }).join();
  EXPECT_EQ(other, GRCORE_ERR_INVALID) << "owner thread only";
  grcore_type_registry_release(r);
}

TEST(Registry, APinnedRegistryCannotBeDetachedAndPinNeedsItAttached) {
  Desc d = make("point", 1);
  GRCORE_TypeRegistry * r = sealed_with({&d});
  const GRCORE_RegisteredType * t = grcore_type_registry_find(r, "point", 1);
  RunWorld w;
  EXPECT_EQ(grcore_context_registry_pin(w.ctx, t), GRCORE_ERR_INVALID) << "not attached";
  ASSERT_EQ(grcore_context_registry_attach(w.ctx, r), GRCORE_OK);
  EXPECT_FALSE(grcore_context_registry_pinned(w.ctx, r));
  ASSERT_EQ(grcore_context_registry_pin(w.ctx, t), GRCORE_OK);
  ASSERT_EQ(grcore_context_registry_pin(w.ctx, t), GRCORE_OK);
  EXPECT_TRUE(grcore_context_registry_pinned(w.ctx, r));
  EXPECT_EQ(grcore_context_registry_detach(w.ctx, r), GRCORE_ERR_INVALID) << "pinned";
  grcore_type_registry_release(r);
}

TEST(Registry, ARegistryWithAnAffineTypeIsBoundToOneContextUntilItIsDestroyed) {
  Desc affine = make("handle", 1, 0, false);
  GRCORE_TypeRegistry * r = sealed_with({&affine});
  GRCORE_Group * g;
  ASSERT_EQ(grcore_group_create(nullptr, nullptr, &g), GRCORE_OK);
  GRCORE_Context * a;
  GRCORE_Context * b;
  ASSERT_EQ(grcore_context_create(g, nullptr, &a), GRCORE_OK);
  ASSERT_EQ(grcore_context_create(g, nullptr, &b), GRCORE_OK);
  ASSERT_EQ(grcore_context_registry_attach(a, r), GRCORE_OK);
  EXPECT_EQ(grcore_context_registry_attach(b, r), GRCORE_ERR_INVALID);
  ASSERT_EQ(grcore_context_destroy(a), GRCORE_OK);
  EXPECT_EQ(grcore_context_registry_attach(b, r), GRCORE_OK) << "unbound by the destroy";
  ASSERT_EQ(grcore_context_registry_detach(b, r), GRCORE_OK);
  GRCORE_Context * c;
  ASSERT_EQ(grcore_context_create(g, nullptr, &c), GRCORE_OK);
  EXPECT_EQ(grcore_context_registry_attach(c, r), GRCORE_OK) << "and by a detach";
  // A thread-safe registry attaches anywhere.
  Desc shared = make("shared", 1);
  GRCORE_TypeRegistry * s = sealed_with({&shared});
  EXPECT_EQ(grcore_context_registry_attach(b, s), GRCORE_OK);
  EXPECT_EQ(grcore_context_registry_attach(c, s), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(b), GRCORE_OK);
  ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
  ASSERT_EQ(grcore_group_destroy(g), GRCORE_OK);
  grcore_type_registry_release(r);
  grcore_type_registry_release(s);
}

namespace {

/* A slot whose destructor, as a heap's finalizer would, reads a type of a
 * registry the context pins, and records whether the registry was still
 * allocated then. */
struct Reader {
  const GRCORE_RegisteredType * type = nullptr;
  TrackingAllocator * tracking = nullptr;
  long live_at_destroy = -1;
  bool read_ok = false;
};
void reader_destroy(GRCORE_Context *, void * value) {
  auto * r = static_cast<Reader *>(value);
  r->live_at_destroy = r->tracking->live;
  GRCORE_TypeIdentity id{};
  r->read_ok = grcore_registered_type_identity(r->type, &id) == GRCORE_OK &&
      std::string(id.name) == "point";
}
const GRCORE_Key kReader = GRCORE_KEY_INIT("reader", GRCORE_CARDINALITY_ONE,
    GRCORE_PHASE_NONE, reader_destroy, nullptr, nullptr, nullptr, nullptr, nullptr);

} // namespace

TEST(Registry, APinIsReleasedLastAtTeardownAfterEverySlotDestructor) {
  TrackingAllocator t;
  Desc d = make("point", 1);
  GRCORE_TypeRegistry * r = sealed_with({&d}, t.get());
  Reader reader;
  reader.type = grcore_type_registry_find(r, "point", 1);
  reader.tracking = &t;
  RunWorld w;
  ASSERT_EQ(grcore_context_registry_attach(w.ctx, r), GRCORE_OK);
  ASSERT_EQ(grcore_context_registry_pin(w.ctx, reader.type), GRCORE_OK);
  ASSERT_EQ(grcore_context_register(w.ctx, &kReader, &reader), GRCORE_OK);
  grcore_type_registry_release(r); // the host lets go first
  EXPECT_GT(t.live, 0) << "the context's pin keeps it";
  ASSERT_EQ(grcore_context_destroy(w.ctx), GRCORE_OK);
  w.ctx = nullptr;
  EXPECT_GT(reader.live_at_destroy, 0) << "alive while the slot destructor ran";
  EXPECT_TRUE(reader.read_ok);
  EXPECT_EQ(t.live, 0) << "and released after it";
}

TEST(Registry, EveryAllocationFailureOfCreateAndAddIsOomAndLeaksNothing) {
  Desc d = make("point", 1);
  bool succeeded = false;
  int failures = 0;
  for (long n = 1; n < 20 && !succeeded; n++) {
    TrackingAllocator t;
    t.fail_at = n;
    GRCORE_TypeRegistry * r = nullptr;
    GRCORE_Result res = grcore_type_registry_create(t.get(), &r);
    if (res == GRCORE_OK) {
      res = grcore_type_registry_add(r, &d.header, kOps, 3, nullptr, nullptr);
      if (res == GRCORE_OK) {
        succeeded = true;
        EXPECT_EQ(grcore_type_registry_count(r), 1u);
      } else {
        EXPECT_EQ(grcore_type_registry_count(r), 0u) << "n=" << n;
      }
      grcore_type_registry_release(r);
    }
    if (res != GRCORE_OK) {
      failures++;
      EXPECT_EQ(res, GRCORE_ERR_OOM) << "n=" << n;
    }
    EXPECT_EQ(t.live, 0) << "n=" << n;
  }
  EXPECT_TRUE(succeeded);
  EXPECT_GE(failures, 4); // the registry, the list, the type, the name
}

TEST(Registry, EveryAllocationFailureOfAttachIsRefusedAndBindsNothing) {
  Desc affine = make("handle", 1, 0, false);
  GRCORE_TypeRegistry * r = sealed_with({&affine});
  bool succeeded = false;
  for (long n = 1; n < 20 && !succeeded; n++) {
    TrackingAllocator t;
    GRCORE_Group * g;
    ASSERT_EQ(grcore_group_create(t.get(), nullptr, &g), GRCORE_OK);
    GRCORE_Context * c;
    ASSERT_EQ(grcore_context_create(g, nullptr, &c), GRCORE_OK);
    t.fail_at = t.calls + n;
    GRCORE_Result res = grcore_context_registry_attach(c, r);
    t.fail_at = 0;
    if (res == GRCORE_OK) {
      succeeded = true;
    } else {
      EXPECT_EQ(res, GRCORE_ERR_OOM) << "n=" << n;
      EXPECT_EQ(grcore_context_registry_count(c), 0u);
      GRCORE_Context * other;
      ASSERT_EQ(grcore_context_create(g, nullptr, &other), GRCORE_OK);
      EXPECT_EQ(grcore_context_registry_attach(other, r), GRCORE_OK)
          << "a refused attach left it unbound, n=" << n;
      ASSERT_EQ(grcore_context_destroy(other), GRCORE_OK);
    }
    ASSERT_EQ(grcore_context_destroy(c), GRCORE_OK);
    ASSERT_EQ(grcore_group_destroy(g), GRCORE_OK);
    EXPECT_EQ(t.live, 0) << "n=" << n;
  }
  EXPECT_TRUE(succeeded);
  grcore_type_registry_release(r);
}

TEST(Registry, IdsFromManyThreadsAreUniqueAndNeverZero) {
  constexpr int kThreads = 8;
  constexpr int kEach = 200;
  std::vector<std::vector<uint64_t>> ids(kThreads);
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; i++) {
    threads.emplace_back([&, i] {
      for (int j = 0; j < kEach; j++) {
        GRCORE_TypeRegistry * r = nullptr;
        EXPECT_EQ(grcore_type_registry_create(nullptr, &r), GRCORE_OK);
        ids[i].push_back(grcore_type_registry_id(r));
        grcore_type_registry_release(r);
      }
    });
  }
  for (auto & t : threads) {
    t.join();
  }
  std::set<uint64_t> all;
  for (auto & v : ids) {
    all.insert(v.begin(), v.end());
  }
  EXPECT_EQ(all.size(), size_t{kThreads * kEach}) << "never reused, even after a release";
  EXPECT_EQ(all.count(0), 0u);
}

TEST(Registry, NullArgumentsAreRefusedOrEmpty) {
  GRCORE_TypeRegistry * r = nullptr;
  EXPECT_EQ(grcore_type_registry_create(nullptr, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_type_registry_next_generation(nullptr, &r), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_type_registry_retain(nullptr), GRCORE_ERR_INVALID);
  grcore_type_registry_release(nullptr);
  EXPECT_EQ(grcore_type_registry_seal(nullptr), GRCORE_ERR_INVALID);
  EXPECT_FALSE(grcore_type_registry_sealed(nullptr));
  EXPECT_EQ(grcore_type_registry_id(nullptr), 0u);
  EXPECT_EQ(grcore_type_registry_generation(nullptr), 0u);
  EXPECT_EQ(grcore_type_registry_count(nullptr), 0u);
  EXPECT_EQ(grcore_type_registry_find(nullptr, "x", 1), nullptr);
  EXPECT_EQ(grcore_registered_type_identity(nullptr, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_registered_type_descriptor(nullptr), nullptr);
  EXPECT_EQ(grcore_registered_type_hash(nullptr), 0u);
  EXPECT_EQ(grcore_registered_type_module(nullptr), nullptr);
  EXPECT_EQ(grcore_registered_type_registry(nullptr), nullptr);
  EXPECT_EQ(grcore_context_registry_attach(nullptr, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_registry_detach(nullptr, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_context_registry_pin(nullptr, nullptr), GRCORE_ERR_INVALID);
  EXPECT_FALSE(grcore_context_registry_pinned(nullptr, nullptr));
  EXPECT_EQ(grcore_context_registry_count(nullptr), 0u);
  EXPECT_EQ(grcore_context_registry_find(nullptr, "x", 1), nullptr);
  EXPECT_EQ(grcore_type_registry_add(nullptr, nullptr, nullptr, 0, nullptr, nullptr),
      GRCORE_ERR_INVALID);
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

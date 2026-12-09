/**
 * @file
 *
 * The engine-neutral host-type header (b/hosttype.h): what it accepts, how a
 * header of another size is read, where an engine's table is, and a table
 * hash that is the same on every target and covers exactly the declared
 * metadata.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include <ghoti.io/runtime-core/runtime-core.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace {

void finalize_noop(const GRCORE_HostType *, void *, size_t) {}

GRCORE_Result encode_noop(const GRCORE_HostType *, const void *, uint8_t *,
    size_t, size_t * out_length) {
  *out_length = 0;
  return GRCORE_OK;
}

GRCORE_Result decode_noop(
    const GRCORE_HostType *, const uint8_t *, size_t, void *) {
  return GRCORE_OK;
}

GRCORE_HostType point() {
  GRCORE_HostType t = GRCORE_HOST_TYPE_INIT("point", 3);
  t.slot_count = 2;
  t.byte_count = 16;
  t.flags = GRCORE_HOST_TYPE_THREAD_SAFE;
  return t;
}

uint64_t hash_of(const GRCORE_HostType & t, std::vector<uint32_t> ops = {}) {
  uint64_t h = 0;
  EXPECT_EQ(grcore_host_type_hash(&t, ops.data(), ops.size(), &h), GRCORE_OK);
  return h;
}

/* Two engines, each with its own operation table after the same header. */
struct EngineAHostType {
  GRCORE_HostType header;
  size_t table_size;
  int (*describe)(void);
};

struct EngineBTable {
  size_t table_size;
  uint32_t marker;
  int (*call)(int);
};

struct EngineBHostType {
  GRCORE_HostType header;
  EngineBTable table;
};

int a_describe() { return 41; }
int b_call(int x) { return x + 1; }

/* What each engine does with a descriptor it is handed: check the header and
 * find its own table. */
int engine_a_read(const GRCORE_HostType * t, GRCORE_HostType * view) {
  if (grcore_host_type_check(t, view) != GRCORE_OK) {
    return -1;
  }
  size_t table_size = 0;
  std::memcpy(&table_size, grcore_host_type_table(t), sizeof table_size);
  if (table_size < sizeof(size_t) + sizeof(int (*)(void))) {
    return -1;
  }
  int (*describe)(void) = nullptr;
  std::memcpy(&describe,
      static_cast<const unsigned char *>(grcore_host_type_table(t)) + sizeof(size_t),
      sizeof describe);
  return describe();
}

int engine_b_read(const GRCORE_HostType * t, GRCORE_HostType * view) {
  if (grcore_host_type_check(t, view) != GRCORE_OK) {
    return -1;
  }
  EngineBTable table;
  std::memcpy(&table, grcore_host_type_table(t), sizeof table);
  if (table.table_size != sizeof(EngineBTable) || table.marker != 0xb0b0u) {
    return -1;
  }
  return table.call(1);
}

} // namespace

/* The layout on an LP64 target (x86-64, aarch64, s390x) and an ILP32 one
 * (i686): a descriptor is read by engines and hosts built separately, so the
 * offsets are part of the contract and are stated, not assumed. */
constexpr size_t P = sizeof(void *);
static_assert(sizeof(size_t) == P, "size_t is pointer-sized on every target the suite builds");
static_assert(offsetof(GRCORE_HostType, size) == 0, "layout");
static_assert(offsetof(GRCORE_HostType, name) == P, "layout");
static_assert(offsetof(GRCORE_HostType, version) == 2 * P, "layout");
static_assert(offsetof(GRCORE_HostType, slot_count) == 2 * P + 4, "layout");
static_assert(offsetof(GRCORE_HostType, byte_count) == 2 * P + 8, "layout");
static_assert(offsetof(GRCORE_HostType, flags) == 2 * P + 12, "layout");
static_assert(offsetof(GRCORE_HostType, user) == 2 * P + 16, "layout");
static_assert(offsetof(GRCORE_HostType, finalizer) == 3 * P + 16, "layout");
static_assert(offsetof(GRCORE_HostType, encode) == 4 * P + 16, "layout");
static_assert(offsetof(GRCORE_HostType, decode) == 5 * P + 16, "layout");
static_assert(offsetof(GRCORE_HostType, weak_slots) == 6 * P + 16, "layout");
static_assert(offsetof(GRCORE_HostType, weak_slot_count) == 7 * P + 16, "layout");
static_assert(sizeof(GRCORE_HostType) == 8 * P + 16, "layout");
static_assert(GRCORE_HOST_TYPE_MIN_SIZE == 3 * P + 16, "the minimum ends after user");
static_assert(offsetof(EngineAHostType, table_size) == sizeof(GRCORE_HostType),
    "an engine's table starts right after the header");

TEST(HostType, TheInitialiserWritesItsOwnSizeAndAnEmptyType) {
  GRCORE_HostType t = GRCORE_HOST_TYPE_INIT("t", 1);
  EXPECT_EQ(t.size, sizeof(GRCORE_HostType));
  EXPECT_EQ(t.slot_count, 0u);
  EXPECT_EQ(t.byte_count, 0u);
  EXPECT_EQ(t.flags, 0u);
  EXPECT_EQ(t.user, nullptr);
  EXPECT_EQ(t.finalizer, nullptr);
  EXPECT_EQ(t.weak_slots, nullptr) << "every slot strong";
  EXPECT_EQ(t.weak_slot_count, 0u);
  GRCORE_HostType view;
  EXPECT_EQ(grcore_host_type_check(&t, &view), GRCORE_OK);
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_OK);
  EXPECT_EQ(grcore_host_type_check(nullptr, &view), GRCORE_ERR_INVALID);
}

TEST(HostType, ANameIsOneToSixtyFourIdentifierCharactersNotStartingWithADigit) {
  const std::string max(GRCORE_HOST_TYPE_NAME_MAX, 'a');
  const std::string over(GRCORE_HOST_TYPE_NAME_MAX + 1, 'a');
  struct Case {
    const char * name;
    bool ok;
  } cases[] = {{"a", true}, {"_", true}, {"Point_3d", true}, {"z9", true},
      {max.c_str(), true}, {nullptr, false}, {"", false}, {"9lives", false},
      {"0", false}, {"a-b", false}, {"a b", false}, {"a.b", false},
      {"\xc3\xa9", false}, {over.c_str(), false}};
  for (const Case & c : cases) {
    GRCORE_HostType t = point();
    t.name = c.name;
    EXPECT_EQ(grcore_host_type_check(&t, nullptr) == GRCORE_OK, c.ok)
        << (c.name ? c.name : "(null)");
  }
}

TEST(HostType, CountsAreBoundedAtTheirStatedMaximums) {
  GRCORE_HostType t = point();
  t.slot_count = GRCORE_HOST_TYPE_SLOTS_MAX;
  t.byte_count = GRCORE_HOST_TYPE_BYTES_MAX;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_OK);
  t.slot_count = GRCORE_HOST_TYPE_SLOTS_MAX + 1;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_ERR_INVALID);
  t.slot_count = GRCORE_HOST_TYPE_SLOTS_MAX;
  t.byte_count = GRCORE_HOST_TYPE_BYTES_MAX + 1;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_ERR_INVALID);
}

TEST(HostType, AFlagThisVersionDoesNotKnowIsRefused) {
  GRCORE_HostType t = point();
  t.flags = GRCORE_HOST_TYPE_FLAGS_KNOWN;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_OK);
  for (unsigned bit = 0; bit < 32; bit++) {
    uint32_t f = 1u << bit;
    if ((f & GRCORE_HOST_TYPE_FLAGS_KNOWN) != 0) {
      continue;
    }
    t.flags = f;
    EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_ERR_INVALID) << bit;
  }
}

TEST(HostType, TheSnapshotHooksComeTogetherOrNotAtAll) {
  GRCORE_HostType t = point();
  t.encode = encode_noop;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_ERR_INVALID);
  t.encode = nullptr;
  t.decode = decode_noop;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_ERR_INVALID);
  t.encode = encode_noop;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_OK);
}

TEST(HostType, ASizeBelowTheMinimumOrOffAlignmentIsRefusedNotRead) {
  const size_t bad[] = {0, 1, GRCORE_HOST_TYPE_MIN_SIZE - sizeof(void *),
      GRCORE_HOST_TYPE_MIN_SIZE - 1, GRCORE_HOST_TYPE_MIN_SIZE + 1,
      sizeof(GRCORE_HostType) + 1};
  for (size_t size : bad) {
    GRCORE_HostType t = point();
    t.size = size;
    EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_ERR_INVALID) << size;
  }
}

TEST(HostType, AnOlderHeaderReadsTheMembersItLacksAsEmpty) {
  // A host compiled when the header ended at `user`: what lies after it in
  // memory belongs to the host's next member (here, the engine's table), and
  // must not be read as a finalizer or a hook.
  struct Old {
    GRCORE_HostType header;
  };
  static_assert(sizeof(Old) == sizeof(GRCORE_HostType), "");
  alignas(GRCORE_HostType) unsigned char buffer[sizeof(GRCORE_HostType) + 64];
  std::memset(buffer, 0xa5, sizeof buffer);
  GRCORE_HostType t = point();
  t.size = GRCORE_HOST_TYPE_MIN_SIZE;
  std::memcpy(buffer, &t, GRCORE_HOST_TYPE_MIN_SIZE);
  const auto * old = reinterpret_cast<const GRCORE_HostType *>(buffer);
  GRCORE_HostType view;
  std::memset(&view, 0x5a, sizeof view);
  ASSERT_EQ(grcore_host_type_check(old, &view), GRCORE_OK);
  EXPECT_EQ(view.size, sizeof(GRCORE_HostType));
  EXPECT_STREQ(view.name, "point");
  EXPECT_EQ(view.slot_count, 2u);
  EXPECT_EQ(view.byte_count, 16u);
  EXPECT_EQ(view.finalizer, nullptr);
  EXPECT_EQ(view.encode, nullptr);
  EXPECT_EQ(view.decode, nullptr);
  EXPECT_EQ(view.weak_slots, nullptr);
  EXPECT_EQ(view.weak_slot_count, 0u);
  // Its table is right after the size it states, not after this version's.
  EXPECT_EQ(grcore_host_type_table(old), buffer + GRCORE_HOST_TYPE_MIN_SIZE);
  // The same type has the same hash at either size.
  EXPECT_EQ(hash_of(*old), hash_of(point()));
}

TEST(HostType, ANewerHeaderIsReadOnlyIfWhatItAddsIsEmpty) {
  alignas(GRCORE_HostType) unsigned char buffer[sizeof(GRCORE_HostType) + 2 * sizeof(void *)];
  std::memset(buffer, 0, sizeof buffer);
  GRCORE_HostType t = point();
  t.finalizer = finalize_noop;
  t.size = sizeof buffer;
  std::memcpy(buffer, &t, sizeof t);
  const auto * newer = reinterpret_cast<const GRCORE_HostType *>(buffer);
  GRCORE_HostType view;
  ASSERT_EQ(grcore_host_type_check(newer, &view), GRCORE_OK);
  EXPECT_EQ(view.size, sizeof(GRCORE_HostType));
  EXPECT_EQ(view.finalizer, finalize_noop);
  EXPECT_EQ(grcore_host_type_table(newer), buffer + sizeof buffer);
  // A member this version does not know, set: a declaration it cannot honor.
  for (size_t i = sizeof(GRCORE_HostType); i < sizeof buffer; i++) {
    buffer[i] = 1;
    EXPECT_EQ(grcore_host_type_check(newer, nullptr), GRCORE_ERR_INVALID) << i;
    buffer[i] = 0;
  }
  EXPECT_EQ(grcore_host_type_check(newer, nullptr), GRCORE_OK);
}

TEST(HostType, TwoEnginesReadOneHeaderAndEachFindsItsOwnTable) {
  GRCORE_HostType common = point();
  common.finalizer = finalize_noop;
  common.encode = encode_noop;
  common.decode = decode_noop;
  static int user_data = 7;
  common.user = &user_data;
  EngineAHostType a = {common, sizeof(size_t) + sizeof(int (*)(void)), a_describe};
  EngineBHostType b = {common, {sizeof(EngineBTable), 0xb0b0u, b_call}};
  GRCORE_HostType va;
  GRCORE_HostType vb;
  EXPECT_EQ(engine_a_read(&a.header, &va), 41);
  EXPECT_EQ(engine_b_read(&b.header, &vb), 2);
  EXPECT_EQ(0, std::memcmp(&va, &vb, sizeof va)) << "both see one type";
  EXPECT_EQ(va.user, &user_data);
  EXPECT_EQ(hash_of(a.header, {1, 2}), hash_of(b.header, {1, 2}));
  // A refused header is refused by both.
  a.header.slot_count = GRCORE_HOST_TYPE_SLOTS_MAX + 1;
  b.header.slot_count = GRCORE_HOST_TYPE_SLOTS_MAX + 1;
  EXPECT_EQ(engine_a_read(&a.header, &va), -1);
  EXPECT_EQ(engine_b_read(&b.header, &vb), -1);
}

TEST(HostType, TheHashIsTheSameOnEveryTarget) {
  // Pinned values: a target whose hash differs reads a snapshot's types as
  // other types. The cross builds (32-bit, big-endian) run this test. The
  // values were computed from the encoding the header describes by a second
  // implementation, not read back from this one.
  GRCORE_HostType t = point();
  EXPECT_EQ(hash_of(t), UINT64_C(0x5034b79005f7e2db));
  EXPECT_EQ(hash_of(t, {3, 1, 2}), UINT64_C(0xc314aacda6789d9c));
  GRCORE_HostType empty = GRCORE_HOST_TYPE_INIT("e", 0);
  EXPECT_EQ(hash_of(empty), UINT64_C(0xb3a6fe517172fc1e));
}

TEST(HostType, TheHashCoversEveryDeclaredFieldAndNoAddress) {
  const GRCORE_HostType base = point();
  const uint64_t h = hash_of(base, {1, 2});
  // Covered: each change gives another hash.
  std::vector<GRCORE_HostType> changed;
  GRCORE_HostType t = base;
  t.name = "pointy";
  changed.push_back(t);
  t = base;
  t.name = "poinT";
  changed.push_back(t);
  t = base;
  t.version = 4;
  changed.push_back(t);
  t = base;
  t.slot_count = 3;
  changed.push_back(t);
  t = base;
  t.byte_count = 17;
  changed.push_back(t);
  t = base;
  t.flags = 0;
  changed.push_back(t);
  t = base;
  t.flags |= GRCORE_HOST_TYPE_VALUE;
  changed.push_back(t);
  for (const GRCORE_HostType & c : changed) {
    EXPECT_NE(hash_of(c, {1, 2}), h) << c.name << " " << c.version;
  }
  EXPECT_NE(hash_of(base, {1}), h);
  EXPECT_NE(hash_of(base, {1, 3}), h);
  EXPECT_NE(hash_of(base, {1, 2, 3}), h);
  EXPECT_NE(hash_of(base), h);
  // Not covered: addresses and the order of the operations.
  static int u = 0;
  t = base;
  t.user = &u;
  t.finalizer = finalize_noop;
  t.encode = encode_noop;
  t.decode = decode_noop;
  EXPECT_EQ(hash_of(t, {1, 2}), h);
  EXPECT_EQ(hash_of(base, {2, 1}), h);
  // The name's bytes, not its address.
  char copy[] = "point";
  t = base;
  t.name = copy;
  EXPECT_EQ(hash_of(t, {1, 2}), h);
}

TEST(HostType, TheHashRefusesWhatItCannotCover) {
  GRCORE_HostType t = point();
  uint64_t h = 99;
  const uint32_t twice[] = {4, 5, 4};
  EXPECT_EQ(grcore_host_type_hash(&t, twice, 3, &h), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_host_type_hash(&t, nullptr, 1, &h), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_host_type_hash(&t, nullptr, 0, nullptr), GRCORE_ERR_INVALID);
  std::vector<uint32_t> many(GRCORE_HOST_TYPE_OPS_MAX + 1);
  for (size_t i = 0; i < many.size(); i++) {
    many[i] = static_cast<uint32_t>(i);
  }
  EXPECT_EQ(grcore_host_type_hash(&t, many.data(), many.size(), &h), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_host_type_hash(&t, many.data(), GRCORE_HOST_TYPE_OPS_MAX, &h), GRCORE_OK);
  h = 99;
  t.name = "9";
  EXPECT_EQ(grcore_host_type_hash(&t, nullptr, 0, &h), GRCORE_ERR_INVALID);
  EXPECT_EQ(h, 99u) << "written only on success";
}

/* ---- Weak slots ------------------------------------------------------- */

namespace {
const uint32_t kCacheWeak[] = {1, 4};
GRCORE_HostType cache() {
  GRCORE_HostType t = GRCORE_HOST_TYPE_INIT("cache", 1);
  t.slot_count = 5;
  t.byte_count = 8;
  t.weak_slots = kCacheWeak;
  t.weak_slot_count = 2;
  return t;
}
uint32_t place(const GRCORE_HostType & t, uint32_t index) {
  uint32_t p = 99;
  EXPECT_EQ(grcore_host_type_slot_place(&t, index, &p), GRCORE_OK) << index;
  return p;
}
} // namespace

TEST(HostType, WeakSlotsAreAStrictlyIncreasingListBelowTheSlotCount) {
  GRCORE_HostType t = cache();
  GRCORE_HostType view;
  ASSERT_EQ(grcore_host_type_check(&t, &view), GRCORE_OK);
  EXPECT_EQ(view.weak_slots, kCacheWeak);
  EXPECT_EQ(view.weak_slot_count, 2u);
  const uint32_t twice[] = {1, 1};
  const uint32_t backwards[] = {4, 1};
  const uint32_t past[] = {1, 5};
  const uint32_t last[] = {4};
  for (auto bad : {twice, backwards, past}) {
    t = cache();
    t.weak_slots = bad;
    EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_ERR_INVALID) << bad[0] << "," << bad[1];
  }
  t = cache();
  t.weak_slots = last;  // the last slot, alone
  t.weak_slot_count = 1;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_OK);
  t = cache();
  t.weak_slots = nullptr;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_ERR_INVALID) << "a count with no list";
  t.weak_slot_count = 0;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_OK);
  t = cache();
  t.weak_slot_count = 0;  // a list with no count names nothing
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_OK);
  // More weak slots than slots cannot all be below the count; the check says
  // so before it reads past the list's end.
  t = cache();
  t.slot_count = 1;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_ERR_INVALID);
  // Every slot weak.
  const uint32_t all[] = {0, 1, 2, 3, 4};
  t = cache();
  t.weak_slots = all;
  t.weak_slot_count = 5;
  EXPECT_EQ(grcore_host_type_check(&t, nullptr), GRCORE_OK);
}

TEST(HostType, AnInstancePlacesItsStrongSlotsFirstAndItsWeakSlotsAsOneRun) {
  // Slots 0..4 with 1 and 4 weak: strong 0, 2, 3 at places 0, 1, 2; weak 1, 4
  // at 3, 4.
  GRCORE_HostType t = cache();
  EXPECT_EQ(place(t, 0), 0u);
  EXPECT_EQ(place(t, 2), 1u);
  EXPECT_EQ(place(t, 3), 2u);
  EXPECT_EQ(place(t, 1), 3u);
  EXPECT_EQ(place(t, 4), 4u);
  // A strong slot last, after a weak one: slots 0..3 with 1 weak.
  const uint32_t one[] = {1};
  GRCORE_HostType u = cache();
  u.slot_count = 4;
  u.weak_slots = one;
  u.weak_slot_count = 1;
  EXPECT_EQ(place(u, 0), 0u);
  EXPECT_EQ(place(u, 2), 1u);
  EXPECT_EQ(place(u, 3), 2u);
  EXPECT_EQ(place(u, 1), 3u);
  // No weak slots: every slot at its index.
  GRCORE_HostType p = point();
  EXPECT_EQ(place(p, 0), 0u);
  EXPECT_EQ(place(p, 1), 1u);
  // Every slot weak: still in index order.
  const uint32_t all[] = {0, 1, 2, 3, 4};
  t.weak_slots = all;
  t.weak_slot_count = 5;
  for (uint32_t i = 0; i < 5; i++) {
    EXPECT_EQ(place(t, i), i);
  }
  // A permutation of 0..slot_count-1 over a larger, irregular list.
  std::vector<uint32_t> weak;
  for (uint32_t i = 0; i < 200; i += 3 + (i % 7)) {
    weak.push_back(i);
  }
  GRCORE_HostType big = GRCORE_HOST_TYPE_INIT("big", 1);
  big.slot_count = 200;
  big.weak_slots = weak.data();
  big.weak_slot_count = weak.size();
  std::vector<int> seen(200, 0);
  const uint32_t strong = 200 - static_cast<uint32_t>(weak.size());
  for (uint32_t i = 0; i < 200; i++) {
    uint32_t at = place(big, i);
    ASSERT_LT(at, 200u);
    seen[at]++;
    bool is_weak = std::find(weak.begin(), weak.end(), i) != weak.end();
    EXPECT_EQ(at >= strong, is_weak) << i;
  }
  EXPECT_EQ(std::count(seen.begin(), seen.end(), 1), 200);
  // Refusals, with the place left alone.
  uint32_t at = 99;
  EXPECT_EQ(grcore_host_type_slot_place(&t, 5, &at), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_host_type_slot_place(&t, 0, nullptr), GRCORE_ERR_INVALID);
  EXPECT_EQ(grcore_host_type_slot_place(nullptr, 0, &at), GRCORE_ERR_INVALID);
  t.weak_slots = nullptr;
  EXPECT_EQ(grcore_host_type_slot_place(&t, 0, &at), GRCORE_ERR_INVALID);
  EXPECT_EQ(at, 99u);
}

TEST(HostType, WhichSlotsAreWeakIsPartOfTheHashAndPinned) {
  // Pinned from the second implementation, as the values above are.
  EXPECT_EQ(hash_of(cache()), UINT64_C(0x53d000e1ddae4d32));
  const uint32_t first[] = {0};
  GRCORE_HostType t = cache();
  t.weak_slots = first;
  t.weak_slot_count = 1;
  EXPECT_EQ(hash_of(t, {7}), UINT64_C(0x4f252bd5b5c289ca));
  // Another set of weak slots is another type; none is the type without them.
  const uint64_t h = hash_of(cache());
  const uint32_t other[] = {1, 3};
  t = cache();
  t.weak_slots = other;
  EXPECT_NE(hash_of(t), h);
  t = cache();
  t.weak_slot_count = 1;
  EXPECT_NE(hash_of(t), h);
  t = cache();
  t.weak_slots = nullptr;
  t.weak_slot_count = 0;
  const uint64_t none = hash_of(t);
  EXPECT_NE(none, h);
  // An empty list hashes as no list: the list's address is not covered.
  t.weak_slots = kCacheWeak;
  EXPECT_EQ(hash_of(t), none);
  std::vector<uint32_t> copy(kCacheWeak, kCacheWeak + 2);
  t = cache();
  t.weak_slots = copy.data();
  EXPECT_EQ(hash_of(t), h);
}

TEST(HostType, AHeaderThatEndsBeforeTheWeakSlotsReadsEverySlotStrong) {
  // A host compiled when the header ended at `decode`; what follows in memory
  // is its table, not a list.
  constexpr size_t kOld = offsetof(GRCORE_HostType, weak_slots);
  alignas(GRCORE_HostType) unsigned char buffer[sizeof(GRCORE_HostType) + 32];
  std::memset(buffer, 0xa5, sizeof buffer);
  GRCORE_HostType t = point();
  t.size = kOld;
  std::memcpy(buffer, &t, kOld);
  const auto * old = reinterpret_cast<const GRCORE_HostType *>(buffer);
  GRCORE_HostType view;
  ASSERT_EQ(grcore_host_type_check(old, &view), GRCORE_OK);
  EXPECT_EQ(view.weak_slots, nullptr);
  EXPECT_EQ(view.weak_slot_count, 0u);
  EXPECT_EQ(place(*old, 1), 1u);
  EXPECT_EQ(hash_of(*old), hash_of(point()));
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

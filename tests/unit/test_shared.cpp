/**
 * @file
 *
 * The shared-region access path (RC-11): relaxed element loads and stores
 * that never tear, and element-wise bulk copy and fill.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include <gtest/gtest.h>

#include <ghoti.io/runtime-core/runtime-core.h>

#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

TEST(Shared, EachWidthReadsAndWritesItsElementAndNoNeighbour) {
  alignas(8) unsigned char bytes[24];
  std::memset(bytes, 0xEE, sizeof bytes);
  grcore_shared_store_u8(bytes + 1, 0x12);
  grcore_shared_store_u16(reinterpret_cast<uint16_t *>(bytes + 2), 0x3456);
  grcore_shared_store_u32(reinterpret_cast<uint32_t *>(bytes + 4), 0x789ABCDEu);
  grcore_shared_store_u64(reinterpret_cast<uint64_t *>(bytes + 8), UINT64_C(0x0123456789ABCDEF));
  EXPECT_EQ(bytes[0], 0xEE);
  EXPECT_EQ(grcore_shared_load_u8(bytes + 1), 0x12);
  EXPECT_EQ(grcore_shared_load_u16(reinterpret_cast<uint16_t *>(bytes + 2)), 0x3456);
  EXPECT_EQ(grcore_shared_load_u32(reinterpret_cast<uint32_t *>(bytes + 4)), 0x789ABCDEu);
  EXPECT_EQ(grcore_shared_load_u64(reinterpret_cast<uint64_t *>(bytes + 8)),
      UINT64_C(0x0123456789ABCDEF));
  for (size_t i = 16; i < sizeof bytes; i++) {
    EXPECT_EQ(bytes[i], 0xEE) << i;
  }
}

namespace {

// `n` elements of `width` bytes holding 1, 2, 3, ... in their low byte.
std::vector<uint64_t> numbered(size_t words) {
  std::vector<uint64_t> v(words, 0);
  auto * b = reinterpret_cast<unsigned char *>(v.data());
  for (size_t i = 0; i < words * 8; i++) {
    b[i] = static_cast<unsigned char>(i + 1);
  }
  return v;
}

} // namespace

TEST(Shared, CopyHasMemmovesResultInBothDirectionsAtEveryWidth) {
  for (size_t element : {1u, 2u, 4u, 8u}) {
    for (long shift : {-2L, -1L, 1L, 2L}) {
      std::vector<uint64_t> buf = numbered(16);
      std::vector<uint64_t> expect = buf;
      auto * b = reinterpret_cast<unsigned char *>(buf.data());
      auto * e = reinterpret_cast<unsigned char *>(expect.data());
      size_t count = 8;
      size_t from = 4 * element;
      size_t to = static_cast<size_t>(static_cast<long>(from) + shift * static_cast<long>(element));
      std::memmove(e + to, e + from, count * element);
      ASSERT_EQ(grcore_shared_copy(b + to, b + from, count, element), GRCORE_OK);
      EXPECT_EQ(buf, expect) << "element " << element << " shift " << shift;
    }
  }
}

TEST(Shared, FillWritesTheLowBytesOfTheValueIntoEachElement) {
  for (size_t element : {1u, 2u, 4u, 8u}) {
    // One element past the three filled, of the widest too.
    std::vector<uint64_t> buf(5, 0);
    auto * b = reinterpret_cast<unsigned char *>(buf.data());
    const uint64_t value = UINT64_C(0x1122334455667788);
    ASSERT_EQ(grcore_shared_fill(b + element, value, 3, element), GRCORE_OK);
    // An element holds the value's low bytes as an integer of its width, in the
    // host's byte order.
    unsigned char stored[8] = {0};
    const uint8_t v1 = static_cast<uint8_t>(value);
    const uint16_t v2 = static_cast<uint16_t>(value);
    const uint32_t v4 = static_cast<uint32_t>(value);
    const void * low = element == 1 ? static_cast<const void *>(&v1)
        : element == 2              ? static_cast<const void *>(&v2)
        : element == 4              ? static_cast<const void *>(&v4)
                                    : static_cast<const void *>(&value);
    std::memcpy(stored, low, element);
    for (size_t i = 0; i < 4 * element + element; i++) {
      bool inside = i >= element && i < 4 * element;
      unsigned char want = inside ? stored[i % element] : 0;
      EXPECT_EQ(b[i], want) << "element " << element << " byte " << i;
    }
  }
}

TEST(Shared, ABadBulkRequestIsRefusedAndTouchesNothing) {
  alignas(8) unsigned char a[32];
  alignas(8) unsigned char b[32];
  std::memset(a, 1, sizeof a);
  std::memset(b, 2, sizeof b);
  constexpr int I = GRCORE_ERR_INVALID;
  EXPECT_EQ(grcore_shared_copy(a, b, 4, 3), I) << "not a width";
  EXPECT_EQ(grcore_shared_copy(a, b, 4, 16), I);
  EXPECT_EQ(grcore_shared_copy(a + 2, b, 2, 4), I) << "a misaligned destination";
  EXPECT_EQ(grcore_shared_copy(a, b + 1, 2, 2), I) << "a misaligned source";
  EXPECT_EQ(grcore_shared_copy(nullptr, b, 1, 1), I);
  EXPECT_EQ(grcore_shared_copy(a, nullptr, 1, 1), I);
  EXPECT_EQ(grcore_shared_copy(a, b, SIZE_MAX / 4 + 1, 8), I) << "a byte length that overflows";
  EXPECT_EQ(grcore_shared_fill(a, 9, 4, 3), I);
  EXPECT_EQ(grcore_shared_fill(a + 4, 9, 1, 8), I);
  EXPECT_EQ(grcore_shared_fill(nullptr, 9, 1, 1), I);
  for (size_t i = 0; i < sizeof a; i++) {
    ASSERT_EQ(a[i], 1) << i;
  }
  // A width that is not one is refused even with nothing to do, so the
  // refusal is the width's and not an alignment's.
  EXPECT_EQ(grcore_shared_copy(a, b, 0, 3), I);
  EXPECT_EQ(grcore_shared_fill(a, 9, 0, 3), I);
  // Nothing to do is not a bad request, whatever the addresses.
  EXPECT_EQ(grcore_shared_copy(nullptr, nullptr, 0, 4), GRCORE_OK);
  EXPECT_EQ(grcore_shared_fill(nullptr, 0, 0, 8), GRCORE_OK);
}

TEST(Shared, AContendedElementIsNeverSeenTornAndNoAccessRaces) {
  // Writers store two patterns that differ in every byte; readers and a bulk
  // copy see one or the other, never a mix. Under TSan the plain accesses
  // report no race, which is what they exist for.
  alignas(8) uint64_t cells[4] = {0, 0, 0, 0};
  const uint64_t a = 0;
  const uint64_t b = ~UINT64_C(0);
  std::atomic<bool> stop{false};
  std::vector<std::thread> writers;
  for (int w = 0; w < 2; w++) {
    writers.emplace_back([&, w] {
      for (int i = 0; !stop; i++) {
        grcore_shared_store_u64(&cells[w], (i & 1) ? a : b);
        grcore_shared_fill(&cells[2 + w], (i & 1) ? a : b, 1, 8);
      }
    });
  }
  size_t torn = 0;
  alignas(8) uint64_t copy[4];
  for (int i = 0; i < 100000; i++) {
    for (int c = 0; c < 4; c++) {
      uint64_t v = grcore_shared_load_u64(&cells[c]);
      torn += v != a && v != b;
    }
    ASSERT_EQ(grcore_shared_copy(copy, cells, 4, 8), GRCORE_OK);
    for (uint64_t v : copy) {
      torn += v != a && v != b;
    }
  }
  stop = true;
  for (auto & t : writers) {
    t.join();
  }
  EXPECT_EQ(torn, 0u);
}

namespace {

template <typename T>
struct AtomicOps;

#define ATOMIC_OPS(W) \
  template <> \
  struct AtomicOps<uint##W##_t> { \
    static uint##W##_t load(const uint##W##_t * a) { return grcore_shared_atomic_load_u##W(a); } \
    static void store(uint##W##_t * a, uint##W##_t v) { grcore_shared_atomic_store_u##W(a, v); } \
    static uint##W##_t exchange(uint##W##_t * a, uint##W##_t v) { return grcore_shared_atomic_exchange_u##W(a, v); } \
    static uint##W##_t add(uint##W##_t * a, uint##W##_t v) { return grcore_shared_atomic_add_u##W(a, v); } \
    static uint##W##_t sub(uint##W##_t * a, uint##W##_t v) { return grcore_shared_atomic_sub_u##W(a, v); } \
    static uint##W##_t and_(uint##W##_t * a, uint##W##_t v) { return grcore_shared_atomic_and_u##W(a, v); } \
    static uint##W##_t or_(uint##W##_t * a, uint##W##_t v) { return grcore_shared_atomic_or_u##W(a, v); } \
    static uint##W##_t xor_(uint##W##_t * a, uint##W##_t v) { return grcore_shared_atomic_xor_u##W(a, v); } \
    static uint##W##_t cas(uint##W##_t * a, uint##W##_t e, uint##W##_t r) { \
      return grcore_shared_atomic_compare_exchange_u##W(a, e, r); \
    } \
  };
ATOMIC_OPS(8)
ATOMIC_OPS(16)
ATOMIC_OPS(32)
ATOMIC_OPS(64)
#undef ATOMIC_OPS

// Each operation returns the old value and leaves the right new one, the
// neighbours untouched; values reach the top bit so a narrower operation shows.
template <typename T>
void check_atomic_width() {
  using A = AtomicOps<T>;
  const T top = static_cast<T>(T(1) << (sizeof(T) * 8 - 1));
  const T ones = static_cast<T>(~T(0));
  alignas(8) T cell[3] = {T(0x5A), T(0), T(0x5A)};
  T * x = &cell[1];
  A::store(x, static_cast<T>(top | 3));
  EXPECT_EQ(A::load(x), static_cast<T>(top | 3));
  EXPECT_EQ(A::exchange(x, T(10)), static_cast<T>(top | 3));
  EXPECT_EQ(A::add(x, ones), T(10)) << "adding all ones subtracts one";
  EXPECT_EQ(A::load(x), T(9));
  EXPECT_EQ(A::sub(x, T(10)), T(9));
  EXPECT_EQ(A::load(x), ones) << "wraps";
  EXPECT_EQ(A::and_(x, static_cast<T>(top | 6)), ones);
  EXPECT_EQ(A::load(x), static_cast<T>(top | 6));
  EXPECT_EQ(A::or_(x, T(1)), static_cast<T>(top | 6));
  EXPECT_EQ(A::load(x), static_cast<T>(top | 7));
  EXPECT_EQ(A::xor_(x, static_cast<T>(top | 2)), static_cast<T>(top | 7));
  EXPECT_EQ(A::load(x), T(5));
  EXPECT_EQ(A::cas(x, T(4), T(99)), T(5)) << "a failed exchange returns what it found";
  EXPECT_EQ(A::load(x), T(5)) << "and writes nothing";
  EXPECT_EQ(A::cas(x, T(5), top), T(5)) << "a successful one returns the expected value";
  EXPECT_EQ(A::load(x), top);
  EXPECT_EQ(cell[0], T(0x5A));
  EXPECT_EQ(cell[2], T(0x5A));
}

template <typename T>
void check_atomic_contention() {
  using A = AtomicOps<T>;
  alignas(8) T x = 0;
  alignas(8) T y = 0;
  constexpr int threads = 4;
  constexpr int rounds = 20000;
  std::vector<std::thread> pool;
  for (int t = 0; t < threads; t++) {
    pool.emplace_back([&] {
      for (int i = 0; i < rounds; i++) {
        A::add(&x, T(3));
        A::sub(&x, T(2));
        // An increment by compare-exchange: lost unless the found value is right.
        T seen = A::load(&y);
        for (;;) {
          T found = A::cas(&y, seen, static_cast<T>(seen + 1));
          if (found == seen) {
            break;
          }
          seen = found;
        }
      }
    });
  }
  for (auto & t : pool) {
    t.join();
  }
  EXPECT_EQ(A::load(&x), static_cast<T>(threads * rounds));
  EXPECT_EQ(A::load(&y), static_cast<T>(threads * rounds));
}

} // namespace

TEST(SharedAtomics, EachOperationAtEachWidthReturnsTheOldValueAndWritesTheNew) {
  check_atomic_width<uint8_t>();
  check_atomic_width<uint16_t>();
  check_atomic_width<uint32_t>();
  check_atomic_width<uint64_t>();
}

TEST(SharedAtomics, ContendingThreadsLoseNoUpdateAtAnyWidth) {
  check_atomic_contention<uint8_t>();
  check_atomic_contention<uint16_t>();
  check_atomic_contention<uint32_t>();
  check_atomic_contention<uint64_t>();
}

TEST(SharedAtomics, StoresAndLoadsAreSequentiallyConsistent) {
  // Store buffering: each thread stores to its own cell, then loads the
  // other's. With one total order over the four accesses at least one load
  // sees the other thread's store; release and acquire alone allow both to
  // see zero, and x86 shows it within a few thousand rounds.
  alignas(8) uint32_t x = 0;
  alignas(8) uint32_t y = 0;
  uint32_t r1 = 0;
  uint32_t r2 = 0;
  std::atomic<int> go{0};
  std::atomic<int> done{0};
  constexpr int rounds = 200000;
  int both_zero = 0;
  std::thread other([&] {
    for (int i = 1; i <= rounds; i++) {
      while (go.load() != i) {
      }
      grcore_shared_atomic_store_u32(&y, 1);
      r2 = grcore_shared_atomic_load_u32(&x);
      done.store(i);
    }
  });
  for (int i = 1; i <= rounds; i++) {
    grcore_shared_atomic_store_u32(&x, 0);
    grcore_shared_atomic_store_u32(&y, 0);
    go.store(i);
    grcore_shared_atomic_store_u32(&x, 1);
    r1 = grcore_shared_atomic_load_u32(&y);
    while (done.load() != i) {
    }
    both_zero += r1 == 0 && r2 == 0;
  }
  other.join();
  EXPECT_EQ(both_zero, 0);
}

TEST(SharedAtomics, TheFourWidthsAndNoOthersAreLockFree) {
  // The 8-byte ones take a lock where the target has no instructions for them.
#if !defined(__GCC_ATOMIC_LLONG_LOCK_FREE) || __GCC_ATOMIC_LLONG_LOCK_FREE != 2
  const bool eight = false;
#else
  const bool eight = true;
#endif
  for (size_t width = 0; width <= 17; width++) {
    bool want = width == 1 || width == 2 || width == 4 || (width == 8 && eight);
    EXPECT_EQ(grcore_shared_is_lock_free(width), want) << width;
  }
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

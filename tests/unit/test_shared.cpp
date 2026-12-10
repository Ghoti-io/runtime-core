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
    std::vector<uint64_t> buf(4, 0);
    auto * b = reinterpret_cast<unsigned char *>(buf.data());
    const uint64_t value = UINT64_C(0x1122334455667788);
    ASSERT_EQ(grcore_shared_fill(b + element, value, 3, element), GRCORE_OK);
    for (size_t i = 0; i < 4 * element + element; i++) {
      bool inside = i >= element && i < 4 * element;
      unsigned char want = inside ? static_cast<unsigned char>(value >> (8 * (i % element))) : 0;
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

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

// Copyright 2015 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/common/globals.h"
#include "src/heap/marking-inl.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8::internal {

class TestWithMarkingBitmap : public ::testing::Test {
 public:
  uint8_t* raw_bitmap() { return reinterpret_cast<uint8_t*>(bitmap()); }
  MarkingBitmap* bitmap() { return &bitmap_; }

 private:
  MarkingBitmap bitmap_;
};

constexpr MarkBit::CellType kMarkedCell =
    std::numeric_limits<MarkBit::CellType>::max();
constexpr MarkBit::CellType kLowerHalfMarkedCell =
    kMarkedCell >> ((sizeof(kMarkedCell) * CHAR_BIT) / 2);
constexpr MarkBit::CellType kHigherHalfMarkedCell = ~kLowerHalfMarkedCell;
constexpr MarkBit::CellType kWhiteCell = static_cast<MarkBit::CellType>(0x0);
constexpr uint8_t kMarkedByte = 0xFF;
constexpr uint8_t kUnmarkedByte = 0x00;

TEST_F(TestWithMarkingBitmap, IsZeroInitialized) {
  // We require all tests to start from a zero-initialized bitmap. Manually
  // verify this invariant here.
  for (size_t i = 0; i < MarkingBitmap::kSize; i++) {
    EXPECT_EQ(raw_bitmap()[i], kUnmarkedByte);
  }
}

TEST_F(TestWithMarkingBitmap, Cells) {
  auto bm = bitmap();
  bm->cells()[1] = kMarkedCell;
  uint8_t* raw = raw_bitmap();
  int second_cell_base = MarkingBitmap::kBytesPerCell;
  for (size_t i = 0; i < MarkingBitmap::kBytesPerCell; i++) {
    EXPECT_EQ(raw[second_cell_base + i], kMarkedByte);
  }
}

TEST_F(TestWithMarkingBitmap, CellsCount) {
  size_t last_cell_index = MarkingBitmap::kCellsCount - 1;
  bitmap()->cells()[last_cell_index] = kMarkedCell;
  // Manually verify on raw memory.
  uint8_t* raw = raw_bitmap();
  for (size_t i = 0; i < MarkingBitmap::kSize; i++) {
    // Last cell should be set.
    if (i >= (MarkingBitmap::kSize - MarkingBitmap::kBytesPerCell)) {
      EXPECT_EQ(raw[i], kMarkedByte);
    } else {
      EXPECT_EQ(raw[i], kUnmarkedByte);
    }
  }
}

TEST_F(TestWithMarkingBitmap, IsClean) {
  auto bm = bitmap();
  EXPECT_TRUE(bm->IsClean());
  bm->cells()[0] = kMarkedCell;
  EXPECT_FALSE(bm->IsClean());
}

TEST_F(TestWithMarkingBitmap, Clear) {
  uint8_t* raw = raw_bitmap();
  for (size_t i = 0; i < MarkingBitmap::kSize; i++) {
    raw[i] = 0xFFu;
  }
  bitmap()->Clear();
  for (size_t i = 0; i < MarkingBitmap::kSize; i++) {
    EXPECT_EQ(raw[i], 0);
  }
}

TEST_F(TestWithMarkingBitmap, ClearUntil) {
  auto bm = bitmap();
  bm->cells()[0] = kMarkedCell;
  bm->cells()[1] = kMarkedCell;
  bm->cells()[2] = kMarkedCell;

  bm->ClearUntil(0);
  EXPECT_EQ(bm->cells()[0], kMarkedCell);
  EXPECT_EQ(bm->cells()[1], kMarkedCell);
  EXPECT_EQ(bm->cells()[2], kMarkedCell);

  bm->ClearUntil(MarkingBitmap::kBitsPerCell / 2);
  EXPECT_EQ(bm->cells()[0], kHigherHalfMarkedCell);
  EXPECT_EQ(bm->cells()[1], kMarkedCell);
  EXPECT_EQ(bm->cells()[2], kMarkedCell);

  bm->ClearUntil(MarkingBitmap::kBitsPerCell);
  EXPECT_EQ(bm->cells()[0], kWhiteCell);
  EXPECT_EQ(bm->cells()[1], kMarkedCell);
  EXPECT_EQ(bm->cells()[2], kMarkedCell);

  bm->ClearUntil(MarkingBitmap::kBitsPerCell + MarkingBitmap::kBitsPerCell / 2);
  EXPECT_EQ(bm->cells()[0], kWhiteCell);
  EXPECT_EQ(bm->cells()[1], kHigherHalfMarkedCell);
  EXPECT_EQ(bm->cells()[2], kMarkedCell);
}

TEST_F(TestWithMarkingBitmap, ClearUntilAcrossCellBoundary) {
  auto bm = bitmap();
  for (int i = 0; i < 3; i++) {
    bm->cells()[0] = kMarkedCell;
    bm->cells()[1] = kMarkedCell;
    bm->ClearUntil(MarkingBitmap::kBitsPerCell + i);
    EXPECT_EQ(bm->cells()[0], kWhiteCell);
    EXPECT_EQ(bm->cells()[1], kMarkedCell << i);
  }
}

TEST_F(TestWithMarkingBitmap, ClearUntilFull) {
  uint8_t* raw = raw_bitmap();
  for (size_t i = 0; i < MarkingBitmap::kSize; i++) {
    raw[i] = kMarkedByte;
  }
  bitmap()->ClearUntil(MarkingBitmap::kLength);
  for (size_t i = 0; i < MarkingBitmap::kSize; i++) {
    EXPECT_EQ(raw[i], kUnmarkedByte);
  }
}

// AllBitsClearInRange() is only used when verifying the heap on the main thread
// so it does not have an atomic implementation.
TEST_F(TestWithMarkingBitmap, AllBitsClearInRange) {
  auto bm = bitmap();

  bm->cells()[0] = kLowerHalfMarkedCell;
  bm->cells()[1] = kHigherHalfMarkedCell;
  bm->cells()[2] = static_cast<MarkBit::CellType>(0x00FF00FFu);

  CHECK(bm->AllBitsClearInRange(MarkingBitmap::kBitsPerCell / 2,
                                MarkingBitmap::kBitsPerCell));
  CHECK(bm->AllBitsClearInRange(
      MarkingBitmap::kBitsPerCell,
      MarkingBitmap::kBitsPerCell + MarkingBitmap::kBitsPerCell / 2));
  CHECK(bm->AllBitsClearInRange(MarkingBitmap::kBitsPerCell * 2 + 8,
                                MarkingBitmap::kBitsPerCell * 2 + 16));
  CHECK(bm->AllBitsClearInRange(MarkingBitmap::kBitsPerCell * 2 + 24,
                                MarkingBitmap::kBitsPerCell * 3));
}

TEST_F(TestWithMarkingBitmap, TransitionMarkBit) {
  auto bitmap = this->bitmap();
  const uint32_t positions[] = {
      MarkingBitmap::kBitsPerCell - 2, MarkingBitmap::kBitsPerCell - 1,
      MarkingBitmap::kBitsPerCell, MarkingBitmap::kLength - 1};
  for (uint32_t position : positions) {
    MarkBit mark_bit = bitmap->MarkBitFromIndexForTesting(position);
    CHECK(!mark_bit.template Get<AccessMode::NON_ATOMIC>());
    CHECK(mark_bit.template Set<AccessMode::NON_ATOMIC>());
    CHECK(mark_bit.template Get<AccessMode::NON_ATOMIC>());
    CHECK(mark_bit.Clear());
    CHECK(!mark_bit.template Get<AccessMode::NON_ATOMIC>());
  }
}

}  // namespace v8::internal

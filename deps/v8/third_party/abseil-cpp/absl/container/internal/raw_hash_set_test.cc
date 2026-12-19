// Copyright 2018 The Abseil Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "absl/container/internal/raw_hash_set.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <ostream>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/internal/cycleclock.h"
#include "absl/base/prefetch.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/internal/container_memory.h"
#include "absl/container/internal/hash_function_defaults.h"
#include "absl/container/internal/hash_policy_testing.h"
#include "absl/container/internal/hashtable_control_bytes.h"
#include "absl/container/internal/hashtable_debug.h"
#include "absl/container/internal/hashtablez_sampler.h"
#include "absl/container/internal/raw_hash_set_resize_impl.h"
#include "absl/container/internal/test_allocator.h"
#include "absl/container/internal/test_instance_tracker.h"
#include "absl/container/node_hash_set.h"
#include "absl/functional/function_ref.h"
#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/memory/memory.h"
#include "absl/meta/type_traits.h"
#include "absl/numeric/bits.h"
#include "absl/numeric/int128.h"
#include "absl/random/random.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace container_internal {

struct RawHashSetTestOnlyAccess {
  template <typename C>
  static auto GetCommon(C&& c) -> decltype(std::forward<C>(c).common()) {
    return std::forward<C>(c).common();
  }
  template <typename C>
  static auto GetSlots(C& c) -> decltype(c.slot_array(c.capacity())) {
    return c.is_small() ? c.single_slot() : c.slot_array(c.capacity());
  }
  template <typename C>
  static size_t CountTombstones(const C& c) {
    return c.common().TombstonesCount();
  }
  template <typename C>
  static const PolicyFunctions& GetPolicyFunctions() {
    return C::GetPolicyFunctions();
  }
};

#if defined(ABSL_INTERNAL_HASHTABLEZ_SAMPLE)
class HashtablezInfoHandlePeer {
 public:
  template <typename C>
  static const HashtablezInfo* GetInfo(C& c) {
    return RawHashSetTestOnlyAccess::GetCommon(c).infoz().info_;
  }
};
#endif  // defined(ABSL_INTERNAL_HASHTABLEZ_SAMPLE)

namespace {

using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::HasSubstr;
using ::testing::Lt;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;
using ::testing::UnorderedElementsAreArray;

// Enables sampling with 1 percent sampling rate and
// resets the rate counter for the current thread.
void SetSamplingRateTo1Percent() {
  SetHashtablezEnabled(true);
  SetHashtablezSampleParameter(100);  // Sample ~1% of tables.
  // Reset rate counter for the current thread.
  TestOnlyRefreshSamplingStateForCurrentThread();
}

// Disables sampling and resets the rate counter for the current thread.
void DisableSampling() {
  SetHashtablezEnabled(false);
  SetHashtablezSampleParameter(1 << 16);
  // Reset rate counter for the current thread.
  TestOnlyRefreshSamplingStateForCurrentThread();
}

// Convenience function to static cast to ctrl_t.
ctrl_t CtrlT(int i) { return static_cast<ctrl_t>(i); }

TEST(RawHashSetLayout, SmallCapacity) {
  {
    SCOPED_TRACE("capacity=1 no alignment after generation");
    constexpr size_t kSlotSize = 1;
    RawHashSetLayout layout(1, kSlotSize, /*slot_align_mask=*/0,
                            /*has_infoz=*/false, /*blocked_element_count=*/0);
    EXPECT_EQ(layout.control_offset(), NumGenerationBytes());
    EXPECT_EQ(layout.slot_offset(), NumGenerationBytes());
    EXPECT_EQ(layout.alloc_size(), NumGenerationBytes() + kSlotSize);
  }
  {
    SCOPED_TRACE("capacity=1 with alignment after generation");
    constexpr size_t kSlotSize = 8;
    constexpr size_t kAlignment = 4;
    RawHashSetLayout layout(1, kSlotSize, /*slot_align_mask=*/kAlignment - 1,
                            /*has_infoz=*/false, /*blocked_element_count=*/0);
    EXPECT_EQ(layout.control_offset(),
              NumGenerationBytes() == 0 ? 0 : kAlignment);
    EXPECT_EQ(layout.slot_offset(), NumGenerationBytes() == 0 ? 0 : kAlignment);
    EXPECT_EQ(layout.alloc_size(), layout.slot_offset() + kSlotSize);
  }
}

TEST(RawHashSetLayout, CreateForSmallNonSooGrowth) {
  for (size_t size : {0u, 1u}) {
    for (size_t slot_align : {1u, 2u, 4u, 8u, 16u}) {
      for (size_t slot_size : {slot_align, slot_align * 2, slot_align * 3}) {
        for (bool has_infoz : {false, true}) {
          RawHashSetLayout expected(NextCapacity(size), slot_size,
                                    /*slot_align_mask=*/slot_align - 1,
                                    has_infoz, /*blocked_element_count=*/0);
          RawHashSetLayout actual =
              RawHashSetLayout::CreateForSmallNonSooGrowth(
                  size, slot_size, /*slot_align_mask=*/slot_align - 1,
                  has_infoz);
          EXPECT_EQ(actual.control_offset(), expected.control_offset());
          EXPECT_EQ(actual.generation_offset(), expected.generation_offset());
          EXPECT_EQ(actual.slot_offset(), expected.slot_offset());
          EXPECT_EQ(actual.alloc_size(), expected.alloc_size());
        }
      }
    }
  }
}

void VerifyMiddleSizeTableLayout(size_t capacity, size_t slot_size,
                                 size_t slot_align, bool has_infoz,
                                 size_t blocked_element_count,
                                 size_t padding = 0) {
  SCOPED_TRACE(testing::Message()
               << "capacity: " << capacity << " slot_size: " << slot_size
               << " slot_align: " << slot_align << " has_infoz: " << has_infoz
               << " blocked_element_count: " << blocked_element_count
               << " padding: " << padding);
  ASSERT_GT(capacity, 1);
  ASSERT_LE(capacity, GrowthInfoLowerBound::kMaxGrowthLeftLowerBound);
  RawHashSetLayout layout(capacity, slot_size,
                          /*slot_align_mask=*/slot_align - 1, has_infoz,
                          blocked_element_count);
  const size_t size_hi_bytes =
      capacity >= kMinCapacityWithSizeHi ? sizeof(uint64_t) : 0;
  EXPECT_EQ(layout.control_offset(),
            padding + size_hi_bytes + NumGenerationBytes());
  size_t expected_slot_offset =
      layout.control_offset() + NumControlBytes(capacity);
  EXPECT_LT(padding, slot_align);
  EXPECT_EQ(expected_slot_offset % slot_align, 0);
  EXPECT_EQ(layout.slot_offset(), expected_slot_offset);
  size_t allocated_values = capacity - blocked_element_count;
  EXPECT_EQ(layout.alloc_size(),
            expected_slot_offset + allocated_values * slot_size);
}

TEST(RawHashSetLayout, MiddleSize) {
  VerifyMiddleSizeTableLayout(/*capacity=*/3, /*slot_size=*/4,
                              /*slot_align=*/1, /*has_infoz=*/false,
                              /*blocked_element_count=*/1,
                              /*padding=*/0);
  VerifyMiddleSizeTableLayout(/*capacity=*/3, /*slot_size=*/4,
                              /*slot_align=*/4, /*has_infoz=*/false,
                              /*blocked_element_count=*/1,
                              /*padding=*/NumGenerationBytes() == 0 ? 1 : 0);
  VerifyMiddleSizeTableLayout(/*capacity=*/7, /*slot_size=*/4,
                              /*slot_align=*/4, /*has_infoz=*/false,
                              /*blocked_element_count=*/1,
                              /*padding=*/NumGenerationBytes() == 0 ? 1 : 0);
  VerifyMiddleSizeTableLayout(/*capacity=*/127, /*slot_size=*/8,
                              /*slot_align=*/8, /*has_infoz=*/false,
                              /*blocked_element_count=*/3,
                              /*padding=*/NumGenerationBytes() == 0 ? 1 : 0);
}

#if defined(ABSL_INTERNAL_HASHTABLEZ_SAMPLE)
TEST(RawHashSetLayout, SmallWithInfoZ) {
  {
    SCOPED_TRACE("capacity=1 no alignment after generation");
    RawHashSetLayout layout(1, /*slot_size=*/1, /*slot_align_mask=*/0,
                            /*has_infoz=*/true, /*blocked_element_count=*/0);
    EXPECT_EQ(layout.control_offset(),
              // Packed growth_left_overflow and size_hi occupy 8 bytes total.
              8 + sizeof(HashtablezInfoHandle) + NumGenerationBytes());
    EXPECT_EQ(layout.slot_offset(), layout.control_offset());
    EXPECT_EQ(layout.alloc_size(), layout.slot_offset() + 1);
  }
  {
    constexpr size_t kSlotSize = 8;
    constexpr size_t kAlignment = 8;
    constexpr size_t kCapacity = 3;
    RawHashSetLayout layout(kCapacity, /*slot_size=*/kSlotSize,
                            /*slot_align_mask=*/kAlignment - 1,
                            /*has_infoz=*/true, /*blocked_element_count=*/0);
    size_t padding = NumGenerationBytes() == 0 ? 1 : 0;
    padding += sizeof(HashtablezInfoHandle) == 4 ? 0 : 4;
    EXPECT_EQ(
        layout.control_offset(),
        // Packed growth_left_overflow and size_hi occupy 8 bytes total.
        8 + sizeof(HashtablezInfoHandle) + padding + NumGenerationBytes());
    size_t expected_slot_offset =
        layout.control_offset() + NumControlBytes(kCapacity);
    EXPECT_EQ(expected_slot_offset % kAlignment, 0);
    EXPECT_EQ(layout.slot_offset(), expected_slot_offset);
    EXPECT_EQ(layout.alloc_size(),
              expected_slot_offset + kCapacity * kSlotSize);
  }
}
#endif  // defined(ABSL_INTERNAL_HASHTABLEZ_SAMPLE)

void VerifyLargeTableLayout(size_t capacity, size_t slot_size,
                            size_t slot_align, bool has_infoz,
                            size_t blocked_element_count) {
  SCOPED_TRACE(testing::Message()
               << "capacity: " << capacity << " slot_size: " << slot_size
               << " slot_align: " << slot_align << " has_infoz: " << has_infoz
               << " blocked_element_count: " << blocked_element_count);
  ASSERT_GT(capacity, GrowthInfoLowerBound::kMaxGrowthLeftLowerBound);
  RawHashSetLayout layout(capacity, slot_size,
                          /*slot_align_mask=*/slot_align - 1, has_infoz,
                          blocked_element_count);
  size_t padding = NumGenerationBytes() == 0 ? 1 : 0;
  // Packed growth_left_overflow and size_hi occupy 8 bytes total.
  EXPECT_EQ(layout.control_offset(),
            padding + (has_infoz ? 8 + sizeof(HashtablezInfoHandle) : 8) +
                NumGenerationBytes());
  size_t expected_slot_offset =
      layout.control_offset() + NumControlBytes(capacity);
  EXPECT_EQ(expected_slot_offset % slot_align, 0);
  EXPECT_EQ(layout.slot_offset(), expected_slot_offset);
  EXPECT_EQ(
      layout.alloc_size(),
      expected_slot_offset + (capacity - blocked_element_count) * slot_size);
}

TEST(RawHashSetLayout, Large) {
  VerifyLargeTableLayout(/*capacity=*/255, /*slot_size=*/8, /*slot_align=*/8,
                         /*has_infoz=*/false, /*blocked_element_count=*/5);
#if defined(ABSL_INTERNAL_HASHTABLEZ_SAMPLE)
  VerifyLargeTableLayout(/*capacity=*/1023, /*slot_size=*/8, /*slot_align=*/8,
                         /*has_infoz=*/true, /*blocked_element_count=*/2);
#endif  // defined(ABSL_INTERNAL_HASHTABLEZ_SAMPLE)
}

TEST(RawHashSetLayout, ExpandCapacityForAllocatedBytes) {
  for (size_t capacity : {79u, 95u, 127u, 239u, 511u}) {
    for (size_t slot_size : {1u, 4u, 8u, 16u, 24u, 56u}) {
      for (size_t slot_align : {1u, 2u, 4u, 8u, 16u}) {
        if (slot_size < slot_align || (slot_size % slot_align) != 0) continue;
        for (bool has_infoz : {false, true}) {
          const size_t slot_align_mask = slot_align - 1;
          const size_t bytes_per_group = 16 * (slot_size + 1);
          for (size_t slack : {size_t{0}, size_t{7}, bytes_per_group - 1,
                               bytes_per_group, 3 * bytes_per_group + 5}) {
            RawHashSetLayout layout(capacity, slot_size, slot_align_mask,
                                    has_infoz, /*blocked_element_count=*/0);
            const size_t max_alloc_bytes = layout.alloc_size() + slack;
            const size_t extra = layout.MaxExtraCapacityForAllocatedBytes(
                max_alloc_bytes, slot_size);
            if (slack < bytes_per_group) {
              EXPECT_EQ(extra, 0);
            } else {
              EXPECT_GT(extra, 0);
              EXPECT_EQ(extra % 16, 0);
            }
            layout.AddCapacity(extra, slot_size);
            const RawHashSetLayout expected(capacity + extra, slot_size,
                                            slot_align_mask, has_infoz,
                                            /*blocked_element_count=*/0);
            EXPECT_EQ(layout.control_offset(), expected.control_offset());
            EXPECT_EQ(layout.generation_offset(), expected.generation_offset());
            EXPECT_EQ(layout.slot_offset(), expected.slot_offset());
            EXPECT_EQ(layout.alloc_size(), expected.alloc_size());
            EXPECT_LE(layout.alloc_size(), max_alloc_bytes);
            EXPECT_GT(RawHashSetLayout(capacity + extra + 16, slot_size,
                                       slot_align_mask, has_infoz,
                                       /*blocked_element_count=*/0)
                          .alloc_size(),
                      max_alloc_bytes);
          }
        }
      }
    }
  }
}

TEST(BlockedInfoTest, ConstructFromComponents) {
  constexpr BlockedInfo info(10, 2);
  EXPECT_EQ(info.log2_period(), 10);
  EXPECT_EQ(info.tail_blocked(), 2);

  constexpr BlockedInfo info_zero(0, 0);
  EXPECT_EQ(info_zero.log2_period(), 0);
  EXPECT_EQ(info_zero.tail_blocked(), 0);

  constexpr BlockedInfo info_max(63, 3);
  EXPECT_EQ(info_max.log2_period(), 63);
  EXPECT_EQ(info_max.tail_blocked(), 3);
}

TEST(HashBitsTest, TestOnlyH2MaskMatchesH2) {
  const size_t mask = TestOnlyH2Mask();
  const h2_t zero_h2 = H2(0);
  size_t num_bits = 0;
  for (size_t i = 0; i < sizeof(size_t) * 8; ++i) {
    const size_t bit = size_t{1} << i;
    const bool in_mask = (mask & bit) != 0;
    EXPECT_EQ(in_mask, H2(bit) != zero_h2) << "bit " << i;
    num_bits += in_mask ? 1 : 0;
  }
  EXPECT_EQ(num_bits, 7);
}

TEST(HashBitsTest, TestOnlyStuckBits) {
  auto stuck_bits = [](size_t h1, size_t h2) {
    HashtablezInfo info;
    info.PrepareForSampling(/*stride=*/1, /*inline_element_size_value=*/8,
                            /*key_size=*/8, /*value_size=*/0,
                            /*soo_capacity_value=*/0);
    RecordInsertMissSlow(&info, h1, /*distance_from_desired=*/0);
    RecordInsertMissSlow(&info, h2, /*distance_from_desired=*/0);
    return TestOnlyStuckBits(info);
  };

  const size_t used_bits = ~TestOnlyIgnoredBitsMask();
  EXPECT_EQ(used_bits & TestOnlyH2Mask(), TestOnlyH2Mask());
  EXPECT_EQ(stuck_bits(0, ~size_t{}), 0);
  EXPECT_EQ(stuck_bits(0, 0), used_bits);
  EXPECT_EQ(stuck_bits(~size_t{}, ~size_t{}), used_bits);

  // Stuck 0 and stuck 1 bits in both H1 bits and H2 bits are reported, while
  // ignored bits are masked out.
  const size_t stuck_zero =
      size_t{0x500} | (size_t{0x500} << (sizeof(size_t) * 8 - 16));
  const size_t stuck_one = TestOnlyH2Mask();
  EXPECT_EQ(stuck_bits(stuck_one, ~stuck_zero | stuck_one),
            (stuck_zero | stuck_one) & used_bits);
}

TEST(HashBitsTest, UnusedBitsHaveHighCollisionRate) {
  const size_t unused_bits = TestOnlyIgnoredBitsMask();
  if (unused_bits == 0) {
    GTEST_SKIP() << "All hash bits are used on this platform.";
  }

  struct UnusedBitsHash {
    size_t unused_bits;
    size_t operator()(size_t x) const {
      return static_cast<size_t>(x * uint64_t{0x9e3779b97f4a7c15}) &
             unused_bits;
    }
  };
  struct CountingEq {
    size_t* calls;
    bool operator()(size_t a, size_t b) const {
      ++(*calls);
      return a == b;
    }
  };

  constexpr size_t kNumElements = 100;
  size_t eq_calls = 0;
  absl::flat_hash_set<size_t, UnusedBitsHash, CountingEq> set(
      1000, UnusedBitsHash{unused_bits}, CountingEq{&eq_calls});

  size_t hashes_or = 0;
  size_t hashes_and = ~size_t{};
  for (size_t i = 0; i < kNumElements; ++i) {
    const size_t h = set.hash_function()(i);
    hashes_or |= h;
    hashes_and &= h;
    set.insert(i);
  }
  // Verify every unused bit actually varied across inserted elements.
  EXPECT_EQ(hashes_or, unused_bits);
  EXPECT_EQ(hashes_and, 0);

  // Hashes differing only in unused bits collide on both H1 and H2, causing
  // quadratic equality checks and long probe chains despite low load factor.
  eq_calls = 0;
  for (size_t i = 0; i < kNumElements; ++i) {
    ASSERT_TRUE(set.contains(i));
  }
  EXPECT_EQ(eq_calls, kNumElements * (kNumElements + 1) / 2);
  EXPECT_GT(GetHashtableDebugProbeSummary(set).mean, 2.0);
}

TEST(BlockedInfoTest, BlockedBefore) {
  constexpr BlockedInfo info3(3, 0);
  EXPECT_EQ(info3.blocked_before(0), 0);
  EXPECT_EQ(info3.blocked_before(7), 0);
  EXPECT_EQ(info3.blocked_before(8), 1);
  EXPECT_EQ(info3.blocked_before(15), 1);
  EXPECT_EQ(info3.blocked_before(16), 2);
  EXPECT_EQ(info3.blocked_before(24), 3);
  EXPECT_EQ(info3.blocked_before(100), 12);

  constexpr BlockedInfo info0(0, 0);
  EXPECT_EQ(info0.blocked_before(0), 0);
  EXPECT_EQ(info0.blocked_before(5), 5);
  EXPECT_EQ(info0.blocked_before(10), 10);

  constexpr BlockedInfo info4(4, 1);
  EXPECT_EQ(info4.blocked_before(0), 0);
  EXPECT_EQ(info4.blocked_before(15), 0);
  EXPECT_EQ(info4.blocked_before(16), 1);
  EXPECT_EQ(info4.blocked_before(31), 1);
  EXPECT_EQ(info4.blocked_before(32), 2);
}

TEST(BlockedInfoTest, TotalBlockedCount) {
  constexpr BlockedInfo info(3, 2);
  EXPECT_EQ(info.total_blocked_count(0), 2);
  EXPECT_EQ(info.total_blocked_count(7), 2);
  EXPECT_EQ(info.total_blocked_count(8), 3);
  EXPECT_EQ(info.total_blocked_count(15), 3);
  EXPECT_EQ(info.total_blocked_count(31), 5);

  constexpr BlockedInfo info_zero(0, 0);
  EXPECT_EQ(info_zero.total_blocked_count(0), 0);
  EXPECT_EQ(info_zero.total_blocked_count(15), 15);

  constexpr BlockedInfo info_tail(5, 3);
  EXPECT_EQ(info_tail.total_blocked_count(31), 3);
  EXPECT_EQ(info_tail.total_blocked_count(63), 4);
}

class GrowthInfoAllocator {
 public:
  explicit GrowthInfoAllocator(size_t capacity) {
    if (capacity <= GrowthInfoLowerBound::kMaxGrowthLeftLowerBound) {
      SanitizerPoisonMemoryRegion(control_.data(), 4);
    }
    if (capacity < kMinCapacityWithSizeHi) {
      SanitizerPoisonMemoryRegion(control_.data() + 4, 4);
    }
    SanitizerPoisonMemoryRegion(control_.data() + kControlStart, 1);
    if constexpr (NumGenerationBytes() > 0) {
      SanitizerPoisonMemoryRegion(control_.data() + 8, NumGenerationBytes());
    }
    common_fields_.set_capacity(capacity);
    common_fields_.set_control(control_.data() + kControlStart);
  }

  ~GrowthInfoAllocator() {
    SanitizerUnpoisonMemoryRegion(control_.data(), control_.size());
  }

  CommonFields* operator->() { return &common_fields_; }
  const CommonFields* operator->() const { return &common_fields_; }

 private:
  static constexpr size_t kControlStart = 8 + NumGenerationBytes();
  // We allocate on heap since ASAN fails to detect access to poisoned memory
  // on stack.
  std::vector<ctrl_t> control_ = std::vector<ctrl_t>(
      9 + NumGenerationBytes(), /*garbage*/ ctrl_t::kSentinel);
  CommonFields common_fields_ = CommonFields(non_soo_tag_t{});
};

TEST(GrowthInfoViewTest, GetGrowthLeft) {
  constexpr size_t kCapacity = 7;
  GrowthInfoAllocator growth_info(kCapacity);
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/5, kCapacity);
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 5);
  EXPECT_EQ(growth_info->GetGrowthLeftTotalSlow(kCapacity), 5);
  growth_info->OverwriteFullAsDeleted();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 5);
  EXPECT_EQ(growth_info->GetGrowthLeftTotalSlow(kCapacity), 5);
}

TEST(GrowthInfoViewTest, HasNoDeleted) {
  constexpr size_t kCapacity = 7;
  GrowthInfoAllocator growth_info(kCapacity);
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/5, kCapacity);
  EXPECT_TRUE(growth_info->GetGrowthInfoLowerBound().HasNoDeleted());
  growth_info->OverwriteFullAsDeleted();
  EXPECT_FALSE(growth_info->GetGrowthInfoLowerBound().HasNoDeleted());
  // After reinitialization we have no deleted slots.
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/5, kCapacity);
  EXPECT_TRUE(growth_info->GetGrowthInfoLowerBound().HasNoDeleted());
}

TEST(GrowthInfoViewTest, HasNoDeletedAndGrowthLeft) {
  constexpr size_t kCapacity = 7;
  GrowthInfoAllocator growth_info(kCapacity);
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/5, kCapacity);
  EXPECT_TRUE(
      growth_info->GetGrowthInfoLowerBound().HasNoDeletedAndGrowthLeft());
  growth_info->OverwriteFullAsDeleted();
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoDeletedAndGrowthLeft());
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/0, kCapacity);
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoDeletedAndGrowthLeft());
  growth_info->OverwriteFullAsDeleted();
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoDeletedAndGrowthLeft());
  // After reinitialization we have no deleted slots.
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/5, kCapacity);
  EXPECT_TRUE(
      growth_info->GetGrowthInfoLowerBound().HasNoDeletedAndGrowthLeft());
}

TEST(GrowthInfoViewTest, HasNoGrowthLeftAndNoDeleted) {
  constexpr size_t kCapacity = 7;
  GrowthInfoAllocator growth_info(kCapacity);
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/1, kCapacity);
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndNoDeleted());
  growth_info->OverwriteEmptyAsFull();
  EXPECT_TRUE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndNoDeleted());
  growth_info->OverwriteFullAsDeleted();
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndNoDeleted());
  growth_info->OverwriteFullAsEmpty();
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndNoDeleted());
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/0, kCapacity);
  EXPECT_TRUE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndNoDeleted());
  growth_info->OverwriteFullAsEmpty();
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndNoDeleted());
}

TEST(GrowthInfoViewTest, OverwriteFullAsEmpty) {
  constexpr size_t kCapacity = 7;
  GrowthInfoAllocator growth_info(kCapacity);
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/5, kCapacity);
  growth_info->OverwriteFullAsEmpty();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 6);
  growth_info->OverwriteFullAsDeleted();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 6);
  growth_info->OverwriteFullAsEmpty();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 7);
  EXPECT_FALSE(growth_info->GetGrowthInfoLowerBound().HasNoDeleted());
}

TEST(GrowthInfoViewTest, OverwriteEmptyAsFull) {
  constexpr size_t kCapacity = 7;
  GrowthInfoAllocator growth_info(kCapacity);
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/5, kCapacity);
  growth_info->OverwriteEmptyAsFull();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 4);
  growth_info->OverwriteFullAsDeleted();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 4);
  growth_info->OverwriteEmptyAsFull();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 3);
  EXPECT_FALSE(growth_info->GetGrowthInfoLowerBound().HasNoDeleted());
}

TEST(GrowthInfoViewTest, OverwriteControlAsFull) {
  constexpr size_t kCapacity = 7;
  GrowthInfoAllocator growth_info(kCapacity);
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/5, kCapacity);
  growth_info->OverwriteControlAsFull(ctrl_t::kEmpty);
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 4);
  growth_info->OverwriteControlAsFull(ctrl_t::kDeleted);
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 4);
  growth_info->OverwriteFullAsDeleted();
  growth_info->OverwriteControlAsFull(ctrl_t::kDeleted);
  // We do not count number of deleted, so the bit sticks till the next rehash.
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoDeletedAndGrowthLeft());
  EXPECT_FALSE(growth_info->GetGrowthInfoLowerBound().HasNoDeleted());
}

TEST(GrowthInfoViewTest, HasNoGrowthLeftAndHaveDeleted) {
  constexpr size_t kCapacity = 7;
  GrowthInfoAllocator growth_info(kCapacity);
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/1, kCapacity);
  growth_info->OverwriteFullAsDeleted();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 1);
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndHaveDeleted());
  growth_info->OverwriteControlAsFull(ctrl_t::kDeleted);
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 1);
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndHaveDeleted());
  growth_info->OverwriteFullAsEmpty();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 2);
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndHaveDeleted());
  growth_info->OverwriteEmptyAsFull();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 1);
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndHaveDeleted());
  growth_info->OverwriteEmptyAsFull();
  EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 0);
  EXPECT_TRUE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndHaveDeleted());
}

TEST(GrowthInfoViewTest, HasNoGrowthLeftAndHaveDeletedReturnFalseIfNoDeleted) {
  constexpr size_t kCapacity = 7;
  GrowthInfoAllocator growth_info(kCapacity);
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/0, kCapacity);
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasNoGrowthLeftAndHaveDeleted());
}

TEST(GrowthInfoViewTest, HasDeletedAndGrowthLeft) {
  constexpr size_t kCapacity = 7;
  GrowthInfoAllocator growth_info(kCapacity);
  growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/1, kCapacity);
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasDeletedAndGrowthLeft());
  growth_info->OverwriteFullAsDeleted();
  EXPECT_TRUE(growth_info->GetGrowthInfoLowerBound().HasDeletedAndGrowthLeft());
  growth_info->OverwriteEmptyAsFull();
  EXPECT_FALSE(
      growth_info->GetGrowthInfoLowerBound().HasDeletedAndGrowthLeft());
}

TEST(GrowthInfoViewTest, BigCapacityGrowthOverflow) {
  constexpr size_t kCapacity = 255;
  constexpr size_t kOverflowUnit = 64;
  for (bool has_deleted : {true, false}) {
    SCOPED_TRACE(testing::Message() << "has_deleted: " << has_deleted);
    GrowthInfoAllocator growth_info(kCapacity);
    growth_info->InitGrowthLeftNoDeleted(
        /*growth_left=*/GrowthInfoLowerBound::kMaxGrowthLeftLowerBound - 1,
        kCapacity);
    if (has_deleted) {
      growth_info->OverwriteFullAsDeleted();
    }
    EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(),
              GrowthInfoLowerBound::kMaxGrowthLeftLowerBound - 1);
    EXPECT_EQ(growth_info->GetGrowthLeftTotalSlow(kCapacity),
              GrowthInfoLowerBound::kMaxGrowthLeftLowerBound - 1);
    EXPECT_EQ(growth_info->GetGrowthInfoLowerBound().HasNoDeleted(),
              !has_deleted);
    growth_info->OverwriteFullAsEmpty();
    EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(),
              GrowthInfoLowerBound::kMaxGrowthLeftLowerBound);
    EXPECT_EQ(growth_info->GetGrowthLeftTotalSlow(kCapacity),
              GrowthInfoLowerBound::kMaxGrowthLeftLowerBound);
    EXPECT_EQ(growth_info->GetGrowthInfoLowerBound().HasNoDeleted(),
              !has_deleted);
    for (size_t i = 1; i <= 70; ++i) {
      growth_info->OverwriteFullAsEmpty();
      // Carrying at 127 resets lower bound to 64 and increments overflow by 1.
      ASSERT_EQ(growth_info->GetGrowthLeftLowerBound(),
                kOverflowUnit + ((i - 1) % kOverflowUnit));
      ASSERT_EQ(growth_info->GetGrowthLeftTotalSlow(kCapacity),
                GrowthInfoLowerBound::kMaxGrowthLeftLowerBound + i);
      ASSERT_EQ(growth_info->GetGrowthInfoLowerBound().HasNoDeleted(),
                !has_deleted);
    }
  }
}

TEST(GrowthInfoViewTest, RebalanceOnInsert) {
  constexpr size_t kCapacity = 511;
  constexpr size_t kOverflowUnit = 64;
  constexpr size_t kOrigGrowthLeft = 260;
  constexpr size_t kInitialLowerBound = 68;
  for (bool has_deleted : {false, true}) {
    SCOPED_TRACE(testing::Message() << "has_deleted: " << has_deleted);
    GrowthInfoAllocator growth_info(kCapacity);
    growth_info->InitGrowthLeftNoDeleted(/*growth_left=*/kOrigGrowthLeft,
                                         kCapacity);
    if (has_deleted) {
      growth_info->OverwriteFullAsDeleted();
    }

    auto has_no_growth = [has_deleted](const GrowthInfoLowerBound& info) {
      return has_deleted ? info.HasNoGrowthLeftAndHaveDeleted()
                         : info.HasNoGrowthLeftAndNoDeleted();
    };

    auto check_no_rebalance_if_growth_left_with_deleted =
        [&](GrowthInfoAllocator& info) {
          if (!has_deleted) return;
          const size_t growth_left = info->GetGrowthLeftLowerBound();
          if (growth_left > 0) {
            auto lower_bound = info->RebalanceGrowthLeftLowerBound(kCapacity);
            EXPECT_EQ(lower_bound.GetGrowthLeft(), growth_left);
          }
        };

    EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), kInitialLowerBound);
    EXPECT_EQ(growth_info->GetGrowthLeftTotalSlow(kCapacity), kOrigGrowthLeft);
    EXPECT_EQ(growth_info->GetGrowthInfoLowerBound().HasNoDeleted(),
              !has_deleted);
    for (size_t i = 0; i < kInitialLowerBound; ++i) {
      growth_info->OverwriteEmptyAsFull();
      check_no_rebalance_if_growth_left_with_deleted(growth_info);
    }
    EXPECT_TRUE(has_no_growth(growth_info->GetGrowthInfoLowerBound()));
    size_t remaining = kOrigGrowthLeft - kInitialLowerBound;
    while (remaining > 0) {
      auto lower_bound = growth_info->RebalanceGrowthLeftLowerBound(kCapacity);
      EXPECT_EQ(lower_bound.GetGrowthLeft(), kOverflowUnit);
      EXPECT_EQ(lower_bound.HasNoDeleted(), !has_deleted);
      EXPECT_FALSE(has_no_growth(growth_info->GetGrowthInfoLowerBound()));
      EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), kOverflowUnit);
      EXPECT_EQ(growth_info->GetGrowthLeftTotalSlow(kCapacity), remaining);
      for (size_t i = 0; i < kOverflowUnit; ++i) {
        growth_info->OverwriteEmptyAsFull();
        check_no_rebalance_if_growth_left_with_deleted(growth_info);
      }
      remaining -= kOverflowUnit;
      EXPECT_TRUE(has_no_growth(growth_info->GetGrowthInfoLowerBound()));
    }
    {
      auto lower_bound = growth_info->RebalanceGrowthLeftLowerBound(kCapacity);
      EXPECT_EQ(lower_bound.GetGrowthLeft(), 0);
      EXPECT_EQ(lower_bound.HasNoDeleted(), !has_deleted);
    }
    EXPECT_TRUE(has_no_growth(growth_info->GetGrowthInfoLowerBound()));
    EXPECT_EQ(growth_info->GetGrowthLeftLowerBound(), 0);
    EXPECT_EQ(growth_info->GetGrowthLeftTotalSlow(kCapacity), 0);
  }
}

TEST(Util, OptimalMemcpySizeForSooSlotTransfer) {
  EXPECT_EQ(1, OptimalMemcpySizeForSooSlotTransfer(1));
  ASSERT_EQ(4, OptimalMemcpySizeForSooSlotTransfer(2));
  ASSERT_EQ(4, OptimalMemcpySizeForSooSlotTransfer(3));
  ASSERT_EQ(4, OptimalMemcpySizeForSooSlotTransfer(4, /*max_soo_slot_size=*/4));
  if constexpr (MaxSooSlotSize() > 4) {
    for (size_t slot_size = 4; slot_size <= 8; ++slot_size) {
      ASSERT_EQ(8, OptimalMemcpySizeForSooSlotTransfer(slot_size));
    }
  }
}

TEST(Util, NormalizeCapacity) {
  EXPECT_EQ(1, NormalizeCapacity(0));
  EXPECT_EQ(1, NormalizeCapacity(1));
  EXPECT_EQ(3, NormalizeCapacity(2));
  EXPECT_EQ(3, NormalizeCapacity(3));
  EXPECT_EQ(7, NormalizeCapacity(4));
  EXPECT_EQ(7, NormalizeCapacity(7));
  EXPECT_EQ(15, NormalizeCapacity(8));
  EXPECT_EQ(15, NormalizeCapacity(15));
  EXPECT_EQ(15 * 2 + 1, NormalizeCapacity(15 + 1));
  EXPECT_EQ(15 * 2 + 1, NormalizeCapacity(15 + 2));
}

TEST(Util, SizeToCapacitySmallValues) {
  EXPECT_EQ(SizeToCapacity(0), 0);
  EXPECT_EQ(SizeToCapacity(1), 1);
  EXPECT_EQ(SizeToCapacity(2), 3);
  EXPECT_EQ(SizeToCapacity(3), 3);
  EXPECT_EQ(SizeToCapacity(4), 7);
  EXPECT_EQ(SizeToCapacity(5), 7);
  EXPECT_EQ(SizeToCapacity(6), 7);
  EXPECT_EQ(SizeToCapacity(14), 15);
  EXPECT_EQ(SizeToCapacity(15), 31);
  EXPECT_EQ(SizeToCapacity(28), 31);
  EXPECT_EQ(SizeToCapacity(29), 31);
  EXPECT_EQ(SizeToCapacity(30), 31);
  EXPECT_EQ(SizeToCapacity(31), 63);
  EXPECT_EQ(SizeToCapacity(56), 63);
  if (Group::kWidth == 16) {
    EXPECT_EQ(SizeToCapacity(7), 7);
    EXPECT_EQ(SizeToCapacity(57), 63);
    EXPECT_EQ(SizeToCapacity(60), 63);
    EXPECT_EQ(SizeToCapacity(61), 63);
    EXPECT_EQ(SizeToCapacity(62), 63);
  } else {
    EXPECT_EQ(SizeToCapacity(7), 15);
    EXPECT_EQ(SizeToCapacity(57), 127);
  }
}

TEST(Util, CapacityToGrowthSmallValues) {
  EXPECT_EQ(CapacityToGrowth(1), 1);
  EXPECT_EQ(CapacityToGrowth(3), 3);
  EXPECT_EQ(CapacityToGrowth(15), 14);
  EXPECT_EQ(CapacityToGrowth(31), 30);
  if (Group::kWidth == 16) {
    EXPECT_EQ(CapacityToGrowth(7), 7);
    EXPECT_EQ(CapacityToGrowth(31), 30);
    EXPECT_EQ(CapacityToGrowth(63), 62);
  } else {
    EXPECT_EQ(CapacityToGrowth(7), 6);
    EXPECT_EQ(CapacityToGrowth(63), 56);
  }
  EXPECT_EQ(CapacityToGrowth(127), 112);
}

TEST(Table, ReserveGroupWidthCapacity) {
  absl::flat_hash_set<int> set;
  set.reserve(Group::kWidth * 2 - 2);
  EXPECT_EQ(set.capacity(), Group::kWidth * 2 - 1);
  set.reserve(Group::kWidth * 2 - 1);
  EXPECT_EQ(set.capacity(), Group::kWidth * 4 - 1);
  set.reserve(Group::kWidth * 4 - 2);
  EXPECT_EQ(set.capacity(), Group::kWidth * 4 - 1);
}

TEST(Util, GrowthAndCapacity) {
  // Verify that GrowthToCapacity gives the minimum capacity that has enough
  // growth.
  for (size_t growth = 1; growth < 10000; ++growth) {
    SCOPED_TRACE(growth);
    size_t capacity = SizeToCapacity(growth);
    ASSERT_TRUE(IsValidCapacity(capacity));
    // The capacity is large enough for `growth`.
    ASSERT_THAT(CapacityToGrowth(capacity), Ge(growth));
    // For (capacity+1) < kWidth, growth should equal capacity.
    if (capacity + 1 < Group::kWidth) {
      ASSERT_THAT(CapacityToGrowth(capacity), Eq(capacity));
    } else {
      ASSERT_THAT(CapacityToGrowth(capacity), Lt(capacity));
    }
    if (growth != 0 && capacity > 1) {
      // There is no smaller capacity that works.
      ASSERT_THAT(CapacityToGrowth(capacity / 2), Lt(growth)) << capacity;
    }
  }

  for (size_t capacity = Group::kWidth - 1; capacity < 10000;
       capacity = 2 * capacity + 1) {
    SCOPED_TRACE(capacity);
    size_t growth = CapacityToGrowth(capacity);
    ASSERT_THAT(growth, Lt(capacity));
    ASSERT_EQ(SizeToCapacity(growth), capacity);
    ASSERT_EQ(NormalizeCapacity(SizeToCapacity(growth)), capacity);
  }
}

TEST(Util, IsValidCapacityAndRounding) {
  EXPECT_FALSE(IsValidCapacity(0));
  EXPECT_FALSE(IsValidCapacity(~size_t{}));
  for (size_t num = 2; num <= (size_t{1} << 14); ++num) {
    const bool expected =
        absl::has_single_bit(num) || (num >= 32 && num % 16 == 0);
    ASSERT_EQ(IsValidCapacity(num - 1), expected) << num;
  }
  for (size_t n = 1; n < 20000; ++n) {
    if (n > 15) {
      const size_t up = RoundUpToValidCapacity(n);
      ASSERT_TRUE(IsValidCapacity(up)) << n;
      ASSERT_GE(up, n) << n;
    }
    const size_t norm = NormalizeReservedCapacity(n);
    ASSERT_TRUE(IsValidCapacity(norm)) << n;
    ASSERT_GE(norm, n) << n;
    if (n <= kNonPowerOfTwoReserveThreshold) {
      ASSERT_EQ(norm, NormalizeCapacity(n)) << n;
    }
    const size_t rcap = ReservedSizeToCapacity(n);
    const size_t pow2_cap = SizeToCapacity(n);
    ASSERT_TRUE(IsValidCapacity(rcap)) << n;
    ASSERT_GE(CapacityToGrowth(rcap), n) << n;
    ASSERT_LE(rcap, pow2_cap) << n;
    if (rcap < pow2_cap) {
      ASSERT_GT(CapacityToGrowth(rcap), n) << n;
    }
  }
}

TEST(Util, probe_seq) {
  const ProbeCapacity capacity(127);
  probe_seq<16> seq(capacity, /*offset=*/0);
  auto gen = [&]() {
    seq.next();
    return seq.offset();
  };
  std::vector<size_t> offsets(8);
  offsets[0] = seq.offset();
  std::generate_n(offsets.begin() + 1, 7, gen);
  EXPECT_THAT(offsets, ElementsAre(0, 16, 48, 96, 32, 112, 80, 64));

  // Non-power-of-two capacity (`num_positions = 80 = 5 * 16`): triangular
  // steps until step reaches `num_positions - 16` (`= -16 mod num_positions`),
  // then reverse-linear fallback visits every group within
  // `2 * (num_positions / Width)`.
  const ProbeCapacity non_pow2(79);
  seq = probe_seq<16>(non_pow2, /*offset=*/40);
  std::vector<size_t> np2_offsets(9);
  np2_offsets[0] = seq.offset();
  std::generate_n(np2_offsets.begin() + 1, 8, gen);
  EXPECT_THAT(np2_offsets, ElementsAre(40, 56, 8, 56, 40, 24, 8, 72, 56));
  EXPECT_EQ(seq.index(), 8 * 16);
}

template <size_t kWidth>
void VerifyProbeSeqVisitsAllOffsets(std::initializer_list<size_t> positions) {
  for (size_t num_positions : positions) {
    const ProbeCapacity capacity(num_positions - 1);
    ASSERT_EQ(capacity.num_positions(), num_positions);
    const size_t num_groups = num_positions / kWidth;
    const bool is_pow2 = absl::has_single_bit(num_groups);
    for (size_t offset = 0; offset < (std::min)(num_positions, size_t{64});
         ++offset) {
      probe_seq<kWidth> seq(capacity, offset);
      std::vector<bool> seen(num_positions);
      size_t num_unseen = num_positions;
      for (size_t i = 0;; ++i) {
        ASSERT_LT(seq.offset(), num_positions);
        for (size_t j = 0; j < kWidth; ++j) {
          ASSERT_EQ(seq.offset(j), (seq.offset() + j) % num_positions);
          if (!seen[seq.offset(j)]) {
            seen[seq.offset(j)] = true;
            --num_unseen;
          } else {
            ASSERT_FALSE(is_pow2);
          }
        }
        if (num_unseen == 0) {
          if (is_pow2) {
            EXPECT_EQ(i, num_groups - 1);
          }
          break;
        }
        ASSERT_LT(i, 2 * (num_groups - 1));
        seq.next();
      }
    }
  }
}

TEST(Util, ProbeSeqVisitsAllOffsets) {
  VerifyProbeSeqVisitsAllOffsets<16>(
      {16, 32, 48, 80, 96, 112, 128, 160, 1280, 1792});
  VerifyProbeSeqVisitsAllOffsets<8>({8, 16, 32, 48, 80, 96, 112, 128, 160});
}

TEST(Util, ProbeCapacityAndMultiplyHigh) {
  for (size_t cap : {size_t{3}, size_t{15}, size_t{31}, size_t{47}, size_t{79},
                     size_t{127}, size_t{495}, size_t{1087}, size_t{1791}}) {
    const ProbeCapacity pc{HashtableCapacity(cap)};
    EXPECT_EQ(pc.capacity(), cap);
    const size_t n = cap + 1;
    EXPECT_EQ(pc.H1ToOffset(0), 0);
    EXPECT_EQ(pc.H1ToOffset(H1(~size_t{})), n - 1);
    for (size_t pos = 0; pos < (std::min)(2 * n, size_t{256}); ++pos) {
      EXPECT_EQ(pc.Wrap(pos), pos % n);
    }
    for (size_t from = 0; from < (std::min)(n, size_t{64}); ++from) {
      for (size_t pos = 0; pos < (std::min)(n, size_t{64}); ++pos) {
        EXPECT_EQ(pc.Distance(from, pos), (pos + n - from) % n);
      }
    }
  }
  constexpr int kBits = sizeof(size_t) * 8;
  EXPECT_EQ(MultiplyHigh(0, 0), 0);
  EXPECT_EQ(MultiplyHigh(~size_t{}, 1), 0);
  EXPECT_EQ(MultiplyHigh(~size_t{}, 2), 1);
  EXPECT_EQ(MultiplyHigh(~size_t{}, ~size_t{}), ~size_t{} - 1);
  EXPECT_EQ(MultiplyHigh(size_t{1} << (kBits - 1), 6), 3);
}

TEST(Util, TryFindNewIndexInWindow) {
  constexpr size_t kOldNumPositions = 8 * Group::kWidth;
  std::vector<ctrl_t> new_ctrl(2 * kOldNumPositions + Group::kWidth,
                               ctrl_t::kEmpty);
  uint64_t occupied = 0;
  auto try_find = [&](size_t new_offset, size_t old_index, size_t group_index) {
    return TryFindNewIndexInWindow(new_offset, old_index, group_index,
                                   new_ctrl.data(), occupied);
  };

  // Unprobed in first group, tracked in `occupied`.
  const size_t group_index = 2 * Group::kWidth;
  const size_t new_offset = 2 * (group_index + 1) + 1;
  EXPECT_EQ(try_find(new_offset, group_index + 3, group_index), new_offset);
  EXPECT_EQ(try_find(new_offset, group_index + 4, group_index), new_offset + 1);
  occupied |= ((uint64_t{1} << Group::kWidth) - 1)
              << (new_offset + 2 * Group::kWidth - 2 - 2 * group_index);
  EXPECT_EQ(try_find(new_offset, group_index + 4, group_index),
            kProbedElementIndexSentinel);

  // Overflowed first group (`old_offset <= old_index`): checks `new_ctrl`.
  occupied = 0;
  const size_t overflow_offset = 2 * (4 * Group::kWidth - 1);
  for (size_t i = 0; i < 4; ++i) new_ctrl[overflow_offset + i] = CtrlT(1);
  EXPECT_EQ(try_find(overflow_offset, 5 * Group::kWidth - 1, 4 * Group::kWidth),
            overflow_offset + 4);

  // Wrapped around end of old table (`old_offset > old_index`): defers to
  // full probing.
  const size_t wrap_offset = 2 * (kOldNumPositions - 1) + 1;
  EXPECT_EQ(try_find(wrap_offset - 1, /*old_index=*/1, /*group_index=*/0),
            kProbedElementIndexSentinel);
  EXPECT_EQ(try_find(wrap_offset, /*old_index=*/1, /*group_index=*/0),
            kProbedElementIndexSentinel);
}

TEST(HashtableDataTest, HashtableCapacity) {
  HashtableCapacity cap0(0);
  EXPECT_TRUE(cap0.IsValid());
  EXPECT_EQ(cap0.capacity(), 0);
  EXPECT_FALSE(cap0.IsDestroyed());
  EXPECT_FALSE(cap0.IsReentrance());
  EXPECT_FALSE(cap0.IsMovedFrom());
  EXPECT_FALSE(cap0.IsSelfMovedFrom());

  for (size_t i = 0, cap = 0; i < 20; ++i, cap = NextCapacity(cap)) {
    HashtableCapacity capacity(cap);
    ASSERT_TRUE(capacity.IsValid());
    ASSERT_EQ(capacity.capacity(), cap);
  }

  auto destroyed = HashtableCapacity::CreateDestroyed();
  EXPECT_FALSE(destroyed.IsValid());
  EXPECT_TRUE(destroyed.IsDestroyed());

  auto reentrance = HashtableCapacity::CreateReentrance();
  EXPECT_FALSE(reentrance.IsValid());
  EXPECT_TRUE(reentrance.IsReentrance());

  auto moved_from = HashtableCapacity::CreateMovedFrom();
  EXPECT_FALSE(moved_from.IsValid());
  EXPECT_TRUE(moved_from.IsMovedFrom());
  EXPECT_FALSE(moved_from.IsSelfMovedFrom());

  auto self_moved_from = HashtableCapacity::CreateSelfMovedFrom();
  EXPECT_FALSE(self_moved_from.IsValid());
  EXPECT_TRUE(self_moved_from.IsSelfMovedFrom());
  EXPECT_TRUE(self_moved_from.IsMovedFrom());
}

TEST(HashtableDataTest, RawData) {
  for (size_t i = 0, cap = 0; i < 20; ++i, cap = NextCapacity(cap)) {
    HashtableCapacity orig_capacity(cap);
    HashtableCapacity capacity =
        HashtableCapacity::FromRawData(orig_capacity.ToRawData());
    ASSERT_TRUE(capacity.IsValid());
    ASSERT_EQ(capacity.capacity(), cap);
  }
  auto orig_reentrance = HashtableCapacity::CreateReentrance();
  HashtableCapacity reentrance =
      HashtableCapacity::FromRawData(orig_reentrance.ToRawData());
  EXPECT_TRUE(reentrance.IsReentrance());
}

TEST(HashtableDataTest, HashtableInlineDataCapacity) {
  HashtableInlineData data(HashtableCapacity(0), no_seed_empty_tag_t{});
  EXPECT_EQ(data.capacity().capacity(), 0);
  EXPECT_EQ(data.size_lo(), 0);
  EXPECT_TRUE(data.empty());

  for (size_t i = 0, cap = 0; i < 20; ++i, cap = NextCapacity(cap)) {
    data.set_capacity(cap);
    ASSERT_EQ(data.capacity().capacity(), cap);
    ASSERT_EQ(data.is_small(), IsSmallCapacity(cap));
    ASSERT_EQ(data.has_size_hi(), cap >= kMinCapacityWithSizeHi);
  }

  if constexpr (sizeof(size_t) == 8) {
    const size_t max_capacity = static_cast<size_t>(kMaxNumPositions - 1);
    data.set_size_lo(HashtableInlineData::kMaxSizeLo);
    data.init_blocked_element_count(
        HashtableInlineData::kMaxBlockedElementCount);
    data.set_capacity(max_capacity);
    ASSERT_EQ(data.capacity().capacity(), max_capacity);
    ASSERT_EQ(data.size_lo(), HashtableInlineData::kMaxSizeLo);
    ASSERT_EQ(data.blocked_element_count(),
              HashtableInlineData::kMaxBlockedElementCount);
    data.set_blocked_element_count_to_zero();
  }

  // Test overload from `HashtableCapacity` object.
  for (size_t i = 0, cap = 0; i < 20; ++i, cap = NextCapacity(cap)) {
    data.set_capacity(HashtableCapacity(cap));
    ASSERT_EQ(data.capacity().capacity(), cap);
  }

  auto reentrance = HashtableCapacity::CreateReentrance();
  data.set_capacity(reentrance);
  EXPECT_TRUE(data.capacity().IsReentrance());
  EXPECT_FALSE(HashtableCapacity::FromRawData(0).IsValid());
}

TEST(HashtableDataTest, HashtableInlineDataSize) {
  HashtableInlineData data(HashtableCapacity(0), no_seed_empty_tag_t{});
  EXPECT_EQ(data.size_lo(), 0);
  EXPECT_TRUE(data.empty());
  data.increment_size_lo();
  EXPECT_EQ(data.size_lo(), 1);
  EXPECT_FALSE(data.empty());
  EXPECT_FALSE(data.empty_when_small());

  data.set_size_lo(HashtableInlineData::kMaxSizeLo);
  EXPECT_EQ(data.size_lo(), HashtableInlineData::kMaxSizeLo);
  EXPECT_FALSE(data.empty());

  data.decrement_size_lo();
  EXPECT_EQ(data.size_lo(), HashtableInlineData::kMaxSizeLo - 1);

  EXPECT_FALSE(data.has_infoz());
  data.set_has_infoz();
  data.set_size_lo(10);
  EXPECT_EQ(data.size_lo(), 10);
  EXPECT_TRUE(data.has_infoz());
}

TEST(HashtableDataTest, CommonFieldsSizeCarryAndBorrow) {
  constexpr size_t kSizeHiUnit = size_t{1} << HashtableInlineData::kSizeHiShift;
  for (size_t capacity : {size_t{7}, size_t{63}, size_t{127}, size_t{1023}}) {
    GrowthInfoAllocator common(capacity);
    common->set_size_to_zero();
    EXPECT_TRUE(common->empty());
    const size_t max_size = (std::min)(capacity, size_t{200});
    for (size_t i = 1; i <= max_size; ++i) {
      common->increment_size();
      ASSERT_EQ(common->size(), i);
      ASSERT_FALSE(common->empty());
      ASSERT_GT(common->inline_data_for_testing().size_lo(), 0u);
    }
    for (size_t i = max_size; i > 0; --i) {
      common->decrement_size();
      ASSERT_EQ(common->size(), i - 1);
      ASSERT_EQ(common->empty(), i == 1);
      ASSERT_EQ(common->inline_data_for_testing().size_lo() == 0, i == 1);
    }
    EXPECT_TRUE(common->empty());
  }

  GrowthInfoAllocator common(/*capacity=*/1023);
  const auto expect_size = [&](size_t size_hi, size_t size_lo) {
    const size_t expected = size_hi * kSizeHiUnit + size_lo;
    EXPECT_EQ(common->size(), expected);
    EXPECT_EQ(common->size_hi_for_testing(), size_hi);
    EXPECT_EQ(common->inline_data_for_testing().size_lo(), size_lo);
    EXPECT_EQ(common->empty(), expected == 0);
  };
  common->set_size(0);
  expect_size(0, 0);
  common->set_size(kSizeHiUnit);
  expect_size(0, kSizeHiUnit);
  common->set_size(1);
  expect_size(0, 1);
  common->decrement_size();
  expect_size(0, 0);

  // Borrow from `size_hi`, carry back into `size_hi`, and verify hysteresis.
  common->set_size(kSizeHiUnit + 1);
  expect_size(1, 1);
  common->decrement_size();
  expect_size(0, kSizeHiUnit);
  common->increment_size();
  expect_size(0, kSizeHiUnit + 1);
  for (size_t i = 0; i < kSizeHiUnit - 2; ++i) common->increment_size();
  expect_size(0, HashtableInlineData::kMaxSizeLo);
  common->increment_size();
  expect_size(1, kSizeHiUnit);
  common->decrement_size();
  expect_size(1, kSizeHiUnit - 1);

  // Exercise `IncrementSizeAndOverwriteEmptyAsFull` carries without corrupting
  // adjacent inline fields.
  common->set_size_to_zero();
  common->generate_new_seed(/*has_infoz=*/true);
  common->set_has_infoz();
  common->InitGrowthLeftNoDeleted(CapacityToGrowth(1023), 1023);
  for (size_t i = 1; i <= 200; ++i) {
    if (common->GetGrowthLeftLowerBound() == 0) {
      common->RebalanceGrowthLeftLowerBound(1023);
    }
    common->IncrementSizeAndOverwriteEmptyAsFull();
    ASSERT_EQ(common->size(), i);
    ASSERT_TRUE(common->has_infoz());
    ASSERT_EQ(common->capacity(), 1023);
  }
}

TEST(HashtableDataTest, BlockedElementCount) {
  {
    HashtableInlineData data(HashtableCapacity(0), no_seed_empty_tag_t{});
    EXPECT_EQ(data.blocked_element_count(), 0);
  }

  for (size_t i = 0; i <= HashtableInlineData::kMaxBlockedElementCount; ++i) {
    HashtableInlineData data(HashtableCapacity(0), no_seed_empty_tag_t{});
    data.init_blocked_element_count(i);
    EXPECT_EQ(data.blocked_element_count(), i);
    data.set_blocked_element_count_to_zero();
    EXPECT_EQ(data.blocked_element_count(), 0);
  }
}

TEST(HashtableDataTest, MaxStorableSize) {
  GrowthInfoAllocator common(/*capacity=*/1023);
  constexpr size_t kMaxSize = MaxStorableSize();
  common->init_blocked_element_count(3);
  common->set_size(kMaxSize);
  EXPECT_EQ(common->size(), kMaxSize);
  EXPECT_EQ(common->size_hi_for_testing(),
            (kMaxSize - 1) >> HashtableInlineData::kSizeHiShift);
  EXPECT_EQ(common->inline_data_for_testing().size_lo(),
            ((kMaxSize - 1) &
             ((size_t{1} << HashtableInlineData::kSizeHiShift) - 1)) +
                1);
  // We didn't overwrite other fields.
  EXPECT_FALSE(common->has_infoz());
  EXPECT_EQ(common->blocked_element_count(), 3);
  EXPECT_EQ(common->capacity(), 1023);
  // growth_left_overflow handles MaxStorableSize() without disturbing size_hi.
  common->InitGrowthLeftNoDeleted(kMaxSize, /*capacity=*/1023);
  EXPECT_EQ(common->GetGrowthLeftTotalSlow(/*capacity=*/1023), kMaxSize);
  EXPECT_EQ(common->size(), kMaxSize);
}

TEST(HashtableDataTest, HashtableInlineDataMetadata) {
  HashtableInlineData data(HashtableCapacity(0), no_seed_empty_tag_t{});

  // SOO sampling (test this first before seed messes with bit 0)
  EXPECT_FALSE(data.soo_has_tried_sampling());
  data.set_soo_has_tried_sampling();
  EXPECT_TRUE(data.soo_has_tried_sampling());

  data.set_no_seed_for_testing();
  EXPECT_EQ(data.seed().seed(), 0);

  constexpr size_t kSeedShift =
      sizeof(size_t) * 8 - HashtableInlineData::kSeedBitCount;
  std::set<size_t> seeds;
  for (int i = 0; i < 512; ++i) {
    data.generate_new_seed();
    ASSERT_EQ(data.seed().seed() & ((size_t{1} << kSeedShift) - 1), 0);
    seeds.insert(data.seed().seed() >> kSeedShift);
  }
  EXPECT_EQ(seeds.size(), size_t{1} << HashtableInlineData::kSeedBitCount);

  data.set_sampled_seed();
  EXPECT_TRUE(data.is_sampled_seed());

  // Infoz
  EXPECT_FALSE(data.has_infoz());
  data.set_has_infoz();
  EXPECT_TRUE(data.has_infoz());
}

TEST(HashtableDataTest, HashtableInlineDataFullSooConstructor) {
  {
    HashtableInlineData data_soo(HashtableCapacity(1), full_soo_tag_t{},
                                 /*has_tried_sampling=*/true);
    EXPECT_EQ(data_soo.capacity().capacity(), 1);
    EXPECT_EQ(data_soo.size_lo(), 1);
    EXPECT_TRUE(data_soo.soo_has_tried_sampling());
  }

  {
    HashtableInlineData data_soo(HashtableCapacity(1), full_soo_tag_t{},
                                 /*has_tried_sampling=*/false);
    EXPECT_EQ(data_soo.capacity().capacity(), 1);
    EXPECT_EQ(data_soo.size_lo(), 1);
    EXPECT_FALSE(data_soo.soo_has_tried_sampling());
  }
}

TEST(HashtableDataTest, GenerateNewSeedDoesntChangeSize) {
  for (size_t size = 0; size <= HashtableInlineData::kMaxSizeLo; ++size) {
    HashtableInlineData inline_data(HashtableCapacity(15),
                                    no_seed_empty_tag_t{});
    inline_data.set_size_lo(size);
    EXPECT_EQ(inline_data.size_lo(), size);
    inline_data.generate_new_seed();
    EXPECT_EQ(inline_data.size_lo(), size);
  }
}

TEST(Batch, DropDeletes) {
  constexpr size_t kCapacity = 63;
  constexpr size_t kGroupWidth = container_internal::Group::kWidth;
  std::vector<ctrl_t> ctrl(kCapacity + 1 + kGroupWidth);
  ctrl[kCapacity] = ctrl_t::kSentinel;
  std::vector<ctrl_t> pattern = {
      ctrl_t::kEmpty, CtrlT(2), ctrl_t::kDeleted, CtrlT(2),
      ctrl_t::kEmpty, CtrlT(1), ctrl_t::kDeleted};
  for (size_t i = 0; i != kCapacity; ++i) {
    ctrl[i] = pattern[i % pattern.size()];
    if (i < kGroupWidth - 1)
      ctrl[i + kCapacity + 1] = pattern[i % pattern.size()];
  }
  ConvertDeletedToEmptyAndFullToDeleted(ctrl.data(), kCapacity);
  ASSERT_EQ(ctrl[kCapacity], ctrl_t::kSentinel);
  for (size_t i = 0; i < kCapacity + kGroupWidth; ++i) {
    ctrl_t expected = pattern[i % (kCapacity + 1) % pattern.size()];
    if (i == kCapacity) expected = ctrl_t::kSentinel;
    if (expected == ctrl_t::kDeleted) expected = ctrl_t::kEmpty;
    if (IsFull(expected)) expected = ctrl_t::kDeleted;
    EXPECT_EQ(ctrl[i], expected)
        << i << " " << static_cast<int>(pattern[i % pattern.size()]);
  }
}

template <class T, bool kTransferable = false, bool kDestroyTrivial = false>
struct ValuePolicy {
  using slot_type = T;
  using key_type = T;
  using init_type = T;

  using DefaultHash = hash_default_hash<T>;
  using DefaultEq = std::equal_to<T>;
  using DefaultAlloc = std::allocator<T>;

  template <class Allocator, class... Args>
  static void construct(Allocator* alloc, slot_type* slot, Args&&... args) {
    std::allocator_traits<Allocator>::construct(*alloc, slot,
                                                std::forward<Args>(args)...);
  }

  template <class Allocator>
  static auto destroy(Allocator* alloc, slot_type* slot) {
    std::allocator_traits<Allocator>::destroy(*alloc, slot);
    if constexpr (kDestroyTrivial) {
      return std::true_type{};
    } else {
      return std::false_type{};
    }
  }

  template <class Allocator>
  static std::bool_constant<kTransferable> transfer(Allocator* alloc,
                                                    slot_type* new_slot,
                                                    slot_type* old_slot) {
    construct(alloc, new_slot, std::move(*old_slot));
    destroy(alloc, old_slot);
    return {};
  }

  static T& element(slot_type* slot) { return *slot; }

  template <class F, class... Args>
  static decltype(absl::container_internal::DecomposeValue(
      std::declval<F>(), std::declval<Args>()...))
  apply(F&& f, Args&&... args) {
    return absl::container_internal::DecomposeValue(
        std::forward<F>(f), std::forward<Args>(args)...);
  }

  template <class Hash, bool kIsAbsl, size_t kSeedShift>
  static constexpr HashSlotFn get_hash_slot_fn() {
    return nullptr;
  }
};

using IntPolicy = ValuePolicy<int64_t>;
using Uint8Policy = ValuePolicy<uint8_t>;

// For testing SOO.
template <int N>
class SizedValue {
 public:
  SizedValue(int64_t v) {  // NOLINT
    vals_[0] = v;
  }
  SizedValue() : SizedValue(0) {}
  SizedValue(const SizedValue&) = default;
  SizedValue& operator=(const SizedValue&) = default;

  int64_t operator*() const {
    // Suppress erroneous uninitialized memory errors on GCC.
#if !defined(__clang__) && defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
    return vals_[0];
#if !defined(__clang__) && defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
  }
  explicit operator int() const { return **this; }
  explicit operator int64_t() const { return **this; }

  template <typename H>
  friend H AbslHashValue(H h, SizedValue sv) {
    return H::combine(std::move(h), *sv);
  }
  bool operator==(const SizedValue& rhs) const { return **this == *rhs; }

 private:
  static_assert(N % sizeof(int64_t) == 0);
  static_assert(N >= sizeof(int64_t));
  int64_t vals_[N / sizeof(int64_t)];
};
template <int N>
using SizedValuePolicy = ValuePolicy<SizedValue<N>, /*kTransferable=*/true>;

// Value is aligned as type T and contains N copies of it.
template <typename T, int N>
class AlignedValue {
 public:
  AlignedValue(int64_t v) {  // NOLINT
    for (int i = 0; i < N; ++i) {
      vals_[i] = v;
      if (sizeof(T) < sizeof(int64_t)) {
        v >>= (8 * sizeof(T));
      } else {
        v = 0;
      }
    }
  }
  AlignedValue() : AlignedValue(0) {}
  AlignedValue(const AlignedValue&) = default;
  AlignedValue& operator=(const AlignedValue&) = default;

  int64_t operator*() const {
    if (sizeof(T) == sizeof(int64_t)) {
      return vals_[0];
    }
    int64_t result = 0;
    for (int i = N - 1; i >= 0; --i) {
      result <<= (8 * sizeof(T));
      result += vals_[i];
    }
    return result;
  }
  explicit operator int() const { return **this; }
  explicit operator int64_t() const { return **this; }

  template <typename H>
  friend H AbslHashValue(H h, AlignedValue sv) {
    return H::combine(std::move(h), *sv);
  }
  bool operator==(const AlignedValue& rhs) const { return **this == *rhs; }

 private:
  T vals_[N];
};

class StringPolicy {
  template <class F, class K, class V,
            class = std::enable_if_t<
                std::is_convertible_v<const K&, absl::string_view>>>
  decltype(std::declval<F>()(
      std::declval<const absl::string_view&>(), std::piecewise_construct,
      std::declval<std::tuple<K>>(),
      std::declval<V>())) static apply_impl(F&& f,
                                            std::pair<std::tuple<K>, V> p) {
    const absl::string_view& key = std::get<0>(p.first);
    return std::forward<F>(f)(key, std::piecewise_construct, std::move(p.first),
                              std::move(p.second));
  }

 public:
  struct slot_type {
    struct ctor {};

    template <class... Ts>
    explicit slot_type(ctor, Ts&&... ts) : pair(std::forward<Ts>(ts)...) {}

    std::pair<std::string, std::string> pair;
  };

  using key_type = std::string;
  using init_type = std::pair<std::string, std::string>;

  using DefaultHash = void;
  using DefaultEq = void;
  using DefaultAlloc = void;

  template <class allocator_type, class... Args>
  static void construct(allocator_type* alloc, slot_type* slot, Args... args) {
    std::allocator_traits<allocator_type>::construct(
        *alloc, slot, typename slot_type::ctor(), std::forward<Args>(args)...);
  }

  template <class allocator_type>
  static void destroy(allocator_type* alloc, slot_type* slot) {
    std::allocator_traits<allocator_type>::destroy(*alloc, slot);
  }

  template <class allocator_type>
  static void transfer(allocator_type* alloc, slot_type* new_slot,
                       slot_type* old_slot) {
    construct(alloc, new_slot, std::move(old_slot->pair));
    destroy(alloc, old_slot);
  }

  static std::pair<std::string, std::string>& element(slot_type* slot) {
    return slot->pair;
  }

  template <class F, class... Args>
  static auto apply(F&& f, Args&&... args)
      -> decltype(apply_impl(std::forward<F>(f),
                             PairArgs(std::forward<Args>(args)...))) {
    return apply_impl(std::forward<F>(f),
                      PairArgs(std::forward<Args>(args)...));
  }

  template <class Hash, bool kIsAbsl, size_t kSeedShift>
  static constexpr HashSlotFn get_hash_slot_fn() {
    return nullptr;
  }
};

struct StringHash : absl::Hash<absl::string_view> {
  using is_transparent = void;
};
struct StringEq : std::equal_to<absl::string_view> {
  using is_transparent = void;
};

struct StringTable
    : raw_hash_set<StringPolicy, StringHash, StringEq, std::allocator<int>> {
  using Base = typename StringTable::raw_hash_set;
  StringTable() = default;
  using Base::Base;
};

template <typename T, bool kTransferable = false, bool kDestroyTrivial = false,
          class Alloc = std::allocator<T>>
struct ValueTable : InstantiateRawHashSet<
                        ValuePolicy<T, kTransferable, kDestroyTrivial>,
                        hash_default_hash<T>, std::equal_to<T>, Alloc>::type {
  using Base = typename ValueTable::raw_hash_set;
  using Base::Base;
};

using IntTable = ValueTable<int64_t>;
using Uint8Table = ValueTable<uint8_t>;

using TransferableIntTable = ValueTable<int64_t, /*kTransferable=*/true>;

template <typename T>
struct CustomAlloc : std::allocator<T> {
  CustomAlloc() = default;

  template <typename U>
  explicit CustomAlloc(const CustomAlloc<U>& /*other*/) {}

  template <class U>
  struct rebind {
    using other = CustomAlloc<U>;
  };
};

struct CustomAllocIntTable
    : raw_hash_set<IntPolicy, hash_default_hash<int64_t>,
                   std::equal_to<int64_t>, CustomAlloc<int64_t>> {
  using Base = typename CustomAllocIntTable::raw_hash_set;
  using Base::Base;
};

template <typename T>
struct ChangingSizeAndTrackingTypeAlloc : std::allocator<T> {
  ChangingSizeAndTrackingTypeAlloc() = default;

  template <typename U>
  explicit ChangingSizeAndTrackingTypeAlloc(
      const ChangingSizeAndTrackingTypeAlloc<U>& other) {
    EXPECT_EQ(other.type_id,
              ChangingSizeAndTrackingTypeAlloc<U>::ComputeTypeId());
  }

  template <class U>
  struct rebind {
    using other = ChangingSizeAndTrackingTypeAlloc<U>;
  };

  T* allocate(size_t n) {
    EXPECT_EQ(type_id, ComputeTypeId());
    return std::allocator<T>::allocate(n);
  }

  void deallocate(T* p, std::size_t n) {
    EXPECT_EQ(type_id, ComputeTypeId());
    return std::allocator<T>::deallocate(p, n);
  }

  static size_t ComputeTypeId() { return absl::HashOf(typeid(T).name()); }

  // We add extra data to make the allocator size being changed.
  // This also make type_id positioned differently, so that assertions in the
  // allocator can catch bugs more likely.
  char data_before[sizeof(T) * 3] = {0};
  size_t type_id = ComputeTypeId();
  char data_after[sizeof(T) * 5] = {0};
};

struct ChangingSizeAllocIntTable
    : raw_hash_set<IntPolicy, hash_default_hash<int64_t>,
                   std::equal_to<int64_t>,
                   ChangingSizeAndTrackingTypeAlloc<int64_t>> {
  using Base = typename ChangingSizeAllocIntTable::raw_hash_set;
  using Base::Base;
};

struct MinimumAlignmentUint8Table
    : raw_hash_set<Uint8Policy, hash_default_hash<uint8_t>,
                   std::equal_to<uint8_t>, MinimumAlignmentAlloc<uint8_t>> {
  using Base = typename MinimumAlignmentUint8Table::raw_hash_set;
  using Base::Base;
};

// Allows for freezing the allocator to expect no further allocations.
template <typename T>
struct FreezableAlloc : std::allocator<T> {
  explicit FreezableAlloc(bool* f) : frozen(f) {}

  template <typename U>
  explicit FreezableAlloc(const FreezableAlloc<U>& other)
      : frozen(other.frozen) {}

  template <class U>
  struct rebind {
    using other = FreezableAlloc<U>;
  };

  T* allocate(size_t n) {
    EXPECT_FALSE(*frozen);
    return std::allocator<T>::allocate(n);
  }

  bool* frozen;
};

template <int N>
struct FreezableSizedValueSooTable
    : raw_hash_set<SizedValuePolicy<N>,
                   container_internal::hash_default_hash<SizedValue<N>>,
                   std::equal_to<SizedValue<N>>,
                   FreezableAlloc<SizedValue<N>>> {
  using Base = typename FreezableSizedValueSooTable::raw_hash_set;
  using Base::Base;
};

struct BadFastHash {
  template <class T>
  size_t operator()(const T&) const {
    return 0;
  }
};

struct BadHashFreezableIntTable
    : raw_hash_set<IntPolicy, BadFastHash, std::equal_to<int64_t>,
                   FreezableAlloc<int64_t>> {
  using Base = typename BadHashFreezableIntTable::raw_hash_set;
  using Base::Base;
};

struct BadTable : raw_hash_set<IntPolicy, BadFastHash, std::equal_to<int64_t>,
                               std::allocator<int>> {
  using Base = typename BadTable::raw_hash_set;
  BadTable() = default;
  using Base::Base;
};

constexpr size_t kNonSooSize = 2 * sizeof(HeapOrSoo);
using NonSooIntTableSlotType = SizedValue<kNonSooSize>;
static_assert(sizeof(NonSooIntTableSlotType) > MaxSooSlotSize(), "too small");
using NonSooIntTable = ValueTable<NonSooIntTableSlotType>;
using NonSooIntTableTrivialDestroy =
    ValueTable<NonSooIntTableSlotType, /*kTransferable=*/false,
               /*kDestroyTrivial=*/true>;
using SooInt32Table = ValueTable<int32_t, /*kTransferable=*/true>;
using SooIntTable = ValueTable<int64_t, /*kTransferable=*/true>;
using SooIntTableTrivialDestroy =
    ValueTable<int64_t, /*kTransferable=*/true, /*kDestroyTrivial=*/true>;
using NonMemcpyableSooIntTable = ValueTable<int64_t, /*kTransferable=*/false>;
using MemcpyableSooIntCustomAllocTable =
    ValueTable<int64_t, /*kTransferable=*/true, /*kDestroyTrivial=*/false,
               ChangingSizeAndTrackingTypeAlloc<int64_t>>;
using NonMemcpyableSooIntCustomAllocTable =
    ValueTable<int64_t, /*kTransferable=*/false, /*kDestroyTrivial=*/false,
               ChangingSizeAndTrackingTypeAlloc<int64_t>>;

TEST(Table, EmptyFunctorOptimization) {
  static_assert(std::is_empty_v<std::equal_to<absl::string_view>>);
  static_assert(std::is_empty_v<std::allocator<int>>);
#if defined(_MSC_VER) && _MSC_VER < 1929
  // ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS expands to nothing for MSVC compatibility
  // versions below 19.29 (e.g. clang with `-fms-compatibility-version=19.25`),
  // so empty functors still take space.
  GTEST_SKIP() << "ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS is a no-op.";
#endif

  struct MockTable {
    uint64_t size;
    void* ctrl;
  };
  struct StatelessHash {
    size_t operator()(absl::string_view) const { return 0; }
  };
  struct StatefulHash : StatelessHash {
    uint64_t dummy;
  };

  struct GenerationData {
    size_t reserved_growth;
    size_t reservation_size;
    GenerationType* generation;
  };

// Ignore unreachable-code warning. Compiler thinks one branch of each ternary
// conditional is unreachable.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunreachable-code"
#endif
  constexpr size_t mock_size = sizeof(MockTable);
  constexpr size_t generation_size =
      SwisstableGenerationsEnabled() ? sizeof(GenerationData) : 0;
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

  EXPECT_EQ(
      mock_size + generation_size,
      sizeof(
          raw_hash_set<StringPolicy, StatelessHash,
                       std::equal_to<absl::string_view>, std::allocator<int>>));

  EXPECT_EQ(
      mock_size + sizeof(StatefulHash) + generation_size,
      sizeof(
          raw_hash_set<StringPolicy, StatefulHash,
                       std::equal_to<absl::string_view>, std::allocator<int>>));
}

TEST(Table, StandardLayout) {
  struct StatelessHash {
    size_t operator()(absl::string_view) const { return 0; }
  };
  struct StatefulHash : StatelessHash {
    uint64_t dummy;
  };

  // CommonFields is not standard-layout when generations are enabled because
  // both CommonFields and its base class CommonFieldsGenerationInfoEnabled
  // have non-static data members.
  // TODO(b/556853247): Consider using composition with
  // ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS instead of inheritance for
  // CommonFieldsGenerationInfo to satisfy standard layout in ASan/MSan as well.
  const bool expected = !SwisstableGenerationsEnabled();
  EXPECT_EQ(std::is_standard_layout_v<CommonFields>, expected);
  EXPECT_EQ(std::is_standard_layout_v<raw_hash_set<IntPolicy>>, expected);
  EXPECT_EQ(
      (std::is_standard_layout_v<
          raw_hash_set<StringPolicy, StatelessHash,
                       std::equal_to<absl::string_view>, std::allocator<int>>>),
      expected);
  EXPECT_EQ(
      (std::is_standard_layout_v<
          raw_hash_set<StringPolicy, StatefulHash,
                       std::equal_to<absl::string_view>, std::allocator<int>>>),
      expected);
  EXPECT_EQ(std::is_standard_layout_v<IntTable>, expected);
  EXPECT_EQ(std::is_standard_layout_v<SooIntTable>, expected);
  EXPECT_EQ(std::is_standard_layout_v<NonSooIntTable>, expected);
  EXPECT_EQ(std::is_standard_layout_v<ChangingSizeAllocIntTable>, expected);
}

TEST(InstantiateRawHashSetTest, VerifyTypes) {
  using P = ValuePolicy<int>;
  using DA = typename P::DefaultHash;
  using DB = typename P::DefaultEq;
  using DC = typename P::DefaultAlloc;

  struct A {};
  struct B {};
  struct C {};

  EXPECT_TRUE((std::is_same_v<InstantiateRawHashSet<P, A, B, C>::type,
                              raw_hash_set<P, A, B, C>>));
  EXPECT_TRUE((std::is_same_v<InstantiateRawHashSet<P, A, B, DC>::type,
                              raw_hash_set<P, A, B>>));
  EXPECT_TRUE((std::is_same_v<InstantiateRawHashSet<P, A, DB, C>::type,
                              raw_hash_set<P, A, DB, C>>));
  EXPECT_TRUE((std::is_same_v<InstantiateRawHashSet<P, A, DB, DC>::type,
                              raw_hash_set<P, A>>));
  EXPECT_TRUE((std::is_same_v<InstantiateRawHashSet<P, DA, B, C>::type,
                              raw_hash_set<P, DA, B, C>>));
  EXPECT_TRUE((std::is_same_v<InstantiateRawHashSet<P, DA, B, DC>::type,
                              raw_hash_set<P, DA, B>>));
  EXPECT_TRUE((std::is_same_v<InstantiateRawHashSet<P, DA, DB, C>::type,
                              raw_hash_set<P, DA, DB, C>>));
  EXPECT_TRUE((std::is_same_v<InstantiateRawHashSet<P, DA, DB, DC>::type,
                              raw_hash_set<P>>));
}

TEST(Table, Prefetch) {
  IntTable t;
  t.emplace(1);
  // Works for both present and absent keys.
  t.prefetch(1);
  t.prefetch(2);

  static constexpr int size = 10;
  for (int i = 0; i < size; ++i) t.insert(i);
  for (int i = 0; i < size; ++i) {
    t.prefetch(i);
    ASSERT_TRUE(t.find(i) != t.end()) << i;
  }
}

TEST(Table, InsertCollision) {
  BadTable t;
  EXPECT_TRUE(t.find(1) == t.end());
  auto res = t.emplace(1);
  EXPECT_TRUE(res.second);
  EXPECT_THAT(*res.first, 1);
  EXPECT_EQ(1, t.size());

  EXPECT_TRUE(t.find(2) == t.end());
  res = t.emplace(2);
  EXPECT_THAT(*res.first, 2);
  EXPECT_TRUE(res.second);
  EXPECT_EQ(2, t.size());

  EXPECT_THAT(*t.find(1), 1);
  EXPECT_THAT(*t.find(2), 2);
}

// Test that we do not add existent element in case we need to search through
// many groups with deleted elements
TEST(Table, InsertCollisionAndFindAfterDelete) {
  BadTable t;  // all elements go to the same group.
  // Have at least 2 groups with Group::kWidth collisions
  // plus some extra collisions in the last group.
  constexpr size_t kNumInserts = Group::kWidth * 2 + 5;
  for (size_t i = 0; i < kNumInserts; ++i) {
    auto res = t.emplace(i);
    EXPECT_TRUE(res.second);
    EXPECT_THAT(*res.first, i);
    EXPECT_EQ(i + 1, t.size());
  }

  // Remove elements one by one and check
  // that we still can find all other elements.
  for (size_t i = 0; i < kNumInserts; ++i) {
    EXPECT_EQ(1, t.erase(i)) << i;
    for (size_t j = i + 1; j < kNumInserts; ++j) {
      EXPECT_THAT(*t.find(j), j);
      auto res = t.emplace(j);
      EXPECT_FALSE(res.second) << i << " " << j;
      EXPECT_THAT(*res.first, j);
      EXPECT_EQ(kNumInserts - i - 1, t.size());
    }
  }
  EXPECT_TRUE(t.empty());
}

TEST(Table, ReservedTableWithTombstonesDestructWell) {
  constexpr int64_t kCoef = 17;
  for (size_t capacity = Group::kWidth * 2 - 1; capacity < 256;
       capacity = NextCapacity(capacity)) {
    int64_t reserve_size =
        static_cast<int64_t>(CapacityToGrowth(capacity) - capacity / 16);
    IntTable t;
    t.reserve(static_cast<size_t>(reserve_size));
    for (int64_t i = 0; i < reserve_size; ++i) {
      ASSERT_TRUE(t.insert(i * kCoef).second);
    }
    ASSERT_EQ(t.size(), reserve_size);
    ASSERT_GE(t.capacity(),
              ReservedSizeToCapacity(static_cast<size_t>(reserve_size)));
    // Erase and insert values until we get a tombstone.
    for (int64_t i = reserve_size;
         i < static_cast<int64_t>(t.capacity()) * 1000; ++i) {
      ASSERT_EQ(t.erase((i - reserve_size) * kCoef), 1);
      if (RawHashSetTestOnlyAccess::CountTombstones(t) > 0) {
        break;
      }
      ASSERT_TRUE(t.insert(i * kCoef).second);
    }
    ASSERT_GT(RawHashSetTestOnlyAccess::CountTombstones(t), 0);
  }
}

struct BadTwoValuesHash {
  explicit BadTwoValuesHash(size_t other_value) : other_value(other_value) {}
  explicit BadTwoValuesHash(const size_t* other_value_ptr)
      : other_value_ptr(other_value_ptr) {}
  size_t operator()(int64_t x) const {
    return x >= 0
               ? 0
               : (other_value_ptr != nullptr ? *other_value_ptr : other_value);
  }
  size_t other_value = 0;
  const size_t* other_value_ptr = nullptr;
};

struct BadTwoValuesHashTable
    : raw_hash_set<IntPolicy, BadTwoValuesHash, std::equal_to<int64_t>,
                   std::allocator<int>> {
  using Base = typename BadTwoValuesHashTable::raw_hash_set;
  BadTwoValuesHashTable() = default;
  using Base::Base;
};

// Returns a hash value with `H2 == 0` whose initial probe offset for
// `capacity` is `offset`. Used for BadTwoValuesHash::other_value.
size_t FindBadTwoValuesOtherValue(size_t capacity, size_t offset) {
  const absl::uint128 target = absl::uint128{offset} << (sizeof(size_t) * 8);
  const size_t min_h =
      static_cast<size_t>((target + capacity) / (capacity + 1));
  // Round up to a multiple of 128 so `H2(res) == 0` (`H2` uses the low 7 bits).
  constexpr size_t kH2Mask = 0x7f;
  const size_t res = (min_h + kH2Mask) & ~kH2Mask;
  EXPECT_EQ(H2(res), 0);
  EXPECT_EQ(ProbeCapacity(capacity).H1ToOffset(H1(res)), offset);
  return res;
}

TEST(Table, ReservedTableRehashWithoutGrowthWorksWell) {
  if (SwisstableGenerationsEnabled()) {
    GTEST_SKIP() << "Generations enabled, so rehash happening earlier.";
  }
  DisableSampling();
  constexpr int64_t kCoef = 17;
  int retries = 0;
  for (size_t capacity = 31; capacity < 256;
       capacity = NextCapacity(capacity)) {
    SCOPED_TRACE(absl::StrCat("capacity: ", capacity));
    // Number of elements we reserve in order to force a rehash without
    // growth. RehashOrGrowToNextCapacityAndPrepareInsert grow if number of full
    // slots is greater than 25/32 of capacity. We reserve slightly less than
    // 25/32 of capacity to have extra space for tombstones.
    const size_t initial_reserve =
        static_cast<size_t>((capacity - 5) * 25 / 32 - 2);
    size_t other_value = 0;
    BadTwoValuesHashTable t(0, BadTwoValuesHash(&other_value));
    t.reserve(initial_reserve);
    const size_t initial_capacity = t.capacity();
    const size_t neg_offset = initial_capacity > 63 ? 64 : 16;
    // Negative numbers start probing away from offset 0 so tombstones
    // accumulate until the table rehashes in place.
    other_value = FindBadTwoValuesOtherValue(initial_capacity, neg_offset);
    const int64_t reserve_size =
        static_cast<int64_t>((initial_capacity - 5) * 25 / 32 - 2);
    // Remove seed to make table layout deterministic.
    RawHashSetTestOnlyAccess::GetCommon(t).set_no_seed_for_testing();
    for (int64_t i = 1; i <= reserve_size; ++i) {
      ASSERT_TRUE(t.insert(i * kCoef).second);
    }
    ASSERT_EQ(t.size(), reserve_size);
    ASSERT_EQ(t.capacity(), initial_capacity);
    bool rehashed = false;
    int64_t last_erased = 0;
    // We erase and insert until we get a lot of tombstones to force a rehash
    // without growth. It happens relatively quickly because of the
    // intentionally bad hash function that place numbers to the same slot
    // depending on the sign.
    for (int64_t i = 1; i <= reserve_size; ++i) {
      SCOPED_TRACE(absl::StrCat("i: ", i));
      ASSERT_EQ(t.erase(i * kCoef), 1);
      size_t tombstones_before = RawHashSetTestOnlyAccess::CountTombstones(t);
      ASSERT_TRUE(t.insert(-i * kCoef).second);
      size_t tombstones_after = RawHashSetTestOnlyAccess::CountTombstones(t);
      if (tombstones_before > 1 && tombstones_after == 0) {
        ASSERT_EQ(t.capacity(), initial_capacity)
            << "capacity must be preserved";
        rehashed = true;
        last_erased = i;
        break;
      }
    }
    if (!rehashed) {
      // In debug mode rehashing may happen earlier with some probability.
      // See ShouldRehashForBugDetection for details.
      capacity = PreviousCapacity(capacity);
      ++retries;
      ASSERT_LT(retries, 50) << "Too many retries";
      continue;
    }
    // Verify that all elements are still in the table after rehash.
    for (int64_t i = 1; i <= reserve_size; ++i) {
      if (i <= last_erased) {
        ASSERT_TRUE(t.contains(-i * kCoef)) << i;
      } else {
        ASSERT_TRUE(t.contains(i * kCoef)) << i;
      }
    }
  }
}

// This test verifies that we don't rehash in place when we insert an element
// above the growth left threshold. Otherwise we may end up with zero empty
// slots. That would cause hard to debug infinite loop in `find`.
// This test do the following:
// 1. Reserve a table with `kReserveSize` elements.
// 2. Insert `Group::kWidth` elements to fill the first group (due to bad hash
//    function all elements are inserted into the same group).
// 3. Erase one element to create tombstone.
// 4. Insert the same element back. But GrowthInfo still assumes that we may
//    have a tombstone in the table.
// 5. Insert one more element, which should cause a rehash and growth.
TEST(Table,
     ReservedTableResizeNotRehashInplaceIfInsertingElementAboveGrowthLeft) {
  if (SwisstableGenerationsEnabled()) {
    GTEST_SKIP() << "Generations enabled, so rehash happens earlier.\n"
                 << "Note that reservation doesn't prevent rehashing since we "
                    "are erasing one element.";
  }
  DisableSampling();
  constexpr int64_t kCoef = 17;
  constexpr size_t kCapacity = 31;
  constexpr size_t kReserveSize =
      CapacityToGrowth(kCapacity) - kMaxBlockedElementsForLargeTables;

  BadTwoValuesHashTable t(
      0,
      // Negative number goes to the end of the table.
      BadTwoValuesHash(FindBadTwoValuesOtherValue(kCapacity, kCapacity - 4)));
  t.reserve(kReserveSize);
  // Remove seed to make table layout deterministic.
  RawHashSetTestOnlyAccess::GetCommon(t).set_no_seed_for_testing();
  for (int64_t i = 0; i < static_cast<int64_t>(Group::kWidth); ++i) {
    ASSERT_TRUE(t.insert(i * kCoef).second);
  }
  EXPECT_EQ(t.erase(kCoef), 1);
  EXPECT_EQ(RawHashSetTestOnlyAccess::CountTombstones(t), 1);
  EXPECT_TRUE(t.insert(kCoef).second);
  EXPECT_EQ(RawHashSetTestOnlyAccess::CountTombstones(t), 0);
  // We want to test codepath deciding whether to rehash in place or not.
  // For this we need to potentially have tombstone.
  EXPECT_FALSE(RawHashSetTestOnlyAccess::GetCommon(t)
                   .GetGrowthInfoLowerBound()
                   .HasNoDeleted());
  for (int64_t i = static_cast<int64_t>(Group::kWidth);
       i < static_cast<int64_t>(kReserveSize); ++i) {
    ASSERT_TRUE(t.insert(i * kCoef).second);
  }
  EXPECT_EQ(t.size(), kReserveSize);
  EXPECT_EQ(t.capacity(), kCapacity);
  EXPECT_TRUE(t.insert(-57).second);
  EXPECT_EQ(t.size(), kReserveSize + 1);
  EXPECT_EQ(RawHashSetTestOnlyAccess::CountTombstones(t), 0);
  EXPECT_EQ(t.capacity(), NextCapacity(kCapacity));
  for (int64_t i = 0; i < static_cast<int64_t>(kReserveSize); ++i) {
    ASSERT_TRUE(t.contains(i * kCoef));
  }
  EXPECT_TRUE(t.contains(-57));
}

template <class TableType>
class ExtendedSooTest : public testing::Test {};

using ExtendedSooTableTypes =
    ::testing::Types<SooIntTable, SooIntTableTrivialDestroy, NonSooIntTable,
                     NonSooIntTableTrivialDestroy, NonMemcpyableSooIntTable,
                     MemcpyableSooIntCustomAllocTable,
                     NonMemcpyableSooIntCustomAllocTable>;
TYPED_TEST_SUITE(ExtendedSooTest, ExtendedSooTableTypes);

template <class TableType>
class SooTest : public testing::Test {};

using SooTableTypes =
    ::testing::Types<SooIntTable, NonSooIntTable>;
TYPED_TEST_SUITE(SooTest, SooTableTypes);

TYPED_TEST(SooTest, Empty) {
  TypeParam t;
  EXPECT_EQ(0, t.size());
  EXPECT_TRUE(t.empty());
}

TYPED_TEST(SooTest, LookupEmpty) {
  TypeParam t;
  auto it = t.find(0);
  EXPECT_TRUE(it == t.end());
}

TYPED_TEST(SooTest, Insert1) {
  TypeParam t;
  EXPECT_TRUE(t.find(0) == t.end());
  auto res = t.emplace(0);
  EXPECT_TRUE(res.second);
  EXPECT_THAT(*res.first, 0);
  EXPECT_EQ(1, t.size());
  EXPECT_THAT(*t.find(0), 0);
}

TYPED_TEST(SooTest, Insert2) {
  TypeParam t;
  EXPECT_TRUE(t.find(0) == t.end());
  auto res = t.emplace(0);
  EXPECT_TRUE(res.second);
  EXPECT_THAT(*res.first, 0);
  EXPECT_EQ(1, t.size());
  EXPECT_TRUE(t.find(1) == t.end());
  res = t.emplace(1);
  EXPECT_TRUE(res.second);
  EXPECT_THAT(*res.first, 1);
  EXPECT_EQ(2, t.size());
  EXPECT_THAT(*t.find(0), 0);
  EXPECT_THAT(*t.find(1), 1);
}

TYPED_TEST(SooTest, EraseInSmallTables) {
  for (int64_t size = 0; size < 64; ++size) {
    TypeParam t;
    for (int64_t i = 0; i < size; ++i) {
      t.insert(i);
    }
    for (int64_t i = 0; i < size; ++i) {
      t.erase(i);
      EXPECT_EQ(t.size(), size - i - 1);
      for (int64_t j = i + 1; j < size; ++j) {
        EXPECT_THAT(*t.find(j), j);
      }
    }
    EXPECT_TRUE(t.empty());
  }
}

TYPED_TEST(ExtendedSooTest, InsertWithinCapacity) {
  using TableType = TypeParam;
  using ReserveFn = std::function<size_t(size_t, TableType&)>;
  ReserveFn reserve_and_insert = [](size_t size, TableType& t) {
    t.reserve(size);
    size_t cap = t.capacity();
    return cap;
  };
  ReserveFn construct_and_insert = [](size_t size, TableType& t) {
    t = TableType(size);
    size_t cap = t.capacity();
    return cap;
  };
  ReserveFn construct_inisitializer_list_with_reservation =
      [](size_t size, TableType& t) {
        t = TableType({}, size);
        return t.capacity();
      };
  ReserveFn construct_range_iter_with_reservation = [](size_t size,
                                                       TableType& t) {
    std::vector<int> v;
    t = TableType(v.begin(), v.end(), size);
    return t.capacity();
  };

  std::vector<ReserveFn> reserve_and_insert_fns = {
      reserve_and_insert, construct_and_insert,
      construct_inisitializer_list_with_reservation,
      construct_range_iter_with_reservation};
  for (size_t fn_i = 0; fn_i < reserve_and_insert_fns.size(); ++fn_i) {
    ReserveFn reserve_and_insert_fn = reserve_and_insert_fns[fn_i];
    for (int size : {3, 5, 7, 11, 27, 36}) {
      SCOPED_TRACE(absl::StrCat("fn_i: ", fn_i, ", size: ", size));
      TableType t;
      const size_t original_capacity =
          reserve_and_insert_fn(static_cast<size_t>(size), t);
      const auto addr = [&](int i) {
        return reinterpret_cast<uintptr_t>(&*t.find(i));
      };
      // Inserting an element does not change capacity.
      t.insert(0);
      ASSERT_THAT(t.capacity(), original_capacity);
      const uintptr_t original_addr_0 = addr(0);
      // Inserting lots of duplicate elements does not rehash.
      for (int i = 0; i < size * 5; ++i) {
        t.insert(i % size);
      }
      ASSERT_THAT(t.capacity(), original_capacity);
      ASSERT_THAT(addr(0), original_addr_0);
    }
  }
}

TYPED_TEST(ExtendedSooTest, ClearDifferentSizes) {
  for (size_t size = 0; size < 32; ++size) {
    for (bool reserve : {false, true}) {
      for (bool clear_via_erase : {false, true}) {
        SCOPED_TRACE(absl::StrCat("size: ", size, ", reserve: ", reserve,
                                  ", clear_via_erase: ", clear_via_erase));
        TypeParam t;
        if (reserve) {
          t.reserve(size);
        }
        for (size_t i = 0; i < size; ++i) {
          ASSERT_TRUE(t.insert(static_cast<int>(i)).second) << i;
        }
        if (clear_via_erase) {
          t.erase(t.begin(), t.end());
        } else {
          t.clear();
        }
        ASSERT_EQ(t.size(), 0);
        for (size_t i = 0; i < size; ++i) {
          ASSERT_TRUE(t.insert(static_cast<int>(i)).second) << i;
        }
      }
    }
  }
}

TYPED_TEST(ExtendedSooTest, ReserveTwice) {
  // We need to disable hashtablez to avoid issues related to SOO and sampling.
  DisableSampling();

  for (int reserve_size = 0; reserve_size < 32; ++reserve_size) {
    for (int reserve_size2 = reserve_size; reserve_size2 < 32;
         ++reserve_size2) {
      SCOPED_TRACE(absl::StrCat("reserve_size: ", reserve_size,
                                ", reserve_size2: ", reserve_size2));
      TypeParam t;
      t.reserve(static_cast<size_t>(reserve_size));
      {  // Insert first batch of elements.
        size_t cap = t.capacity();
        for (int i = 1; i <= reserve_size; ++i) {
          ASSERT_TRUE(t.insert(i).second) << i;
        }
        ASSERT_EQ(t.capacity(), cap);
      }
      t.reserve(static_cast<size_t>(reserve_size2));
      {  // Insert second batch of elements.
        size_t cap = t.capacity();
        for (int i = reserve_size + 1; i <= reserve_size2; ++i) {
          ASSERT_TRUE(t.insert(i).second) << i;
        }
        ASSERT_EQ(t.capacity(), cap);
      }
      for (int i = 1; i <= reserve_size2; ++i) {
        ASSERT_TRUE(t.contains(i)) << i;
        // Testing missing value to verify that we correctly have empty slots.
        ASSERT_FALSE(t.contains(-i)) << i;
      }
    }
  }
}

TYPED_TEST(ExtendedSooTest, GrowAfterReserve) {
  for (int reserve_size = 1; reserve_size <= 150; ++reserve_size) {
    TypeParam s;
    s.reserve(static_cast<size_t>(reserve_size));
    int size = reserve_size + 1;
    for (int i = 1; i <= size; ++i) {
      ASSERT_TRUE(s.insert(i).second) << i;
      // Testing missing value to verify that we correctly have empty slots.
      ASSERT_FALSE(s.contains(-i)) << i;
    }
    EXPECT_EQ(s.size(), size);
    for (int i = 1; i <= size; ++i) {
      ASSERT_TRUE(s.contains(i)) << i;
      ASSERT_FALSE(s.contains(-i)) << i;
    }
  }
}

TYPED_TEST(ExtendedSooTest, ClearAfterReserve) {
  for (size_t reserve_size :
       std::vector<size_t>{1, 3, 4, 6, 7, 8, 13, 14, 15, 128, 150}) {
    TypeParam s;
    s.reserve(reserve_size);
    for (size_t i = 0; i < reserve_size; ++i) {
      ASSERT_TRUE(s.insert(static_cast<int>(i)).second);
    }
    EXPECT_EQ(s.size(), reserve_size);
    s.clear();
    EXPECT_EQ(s.size(), 0);
    for (size_t i = 0; i < reserve_size; ++i) {
      ASSERT_FALSE(s.contains(static_cast<int>(i))) << i;
    }
    for (size_t i = 0; i < reserve_size; ++i) {
      ASSERT_TRUE(s.insert(static_cast<int>(i)).second) << i;
    }
    for (size_t i = 0; i < reserve_size; ++i) {
      ASSERT_TRUE(s.contains(static_cast<int>(i))) << i;
    }
  }
}

TYPED_TEST(SooTest, ContainsEmpty) {
  TypeParam t;

  EXPECT_FALSE(t.contains(0));
}

TYPED_TEST(SooTest, Contains1) {
  TypeParam t;

  EXPECT_TRUE(t.insert(0).second);
  EXPECT_TRUE(t.contains(0));
  EXPECT_FALSE(t.contains(1));

  EXPECT_EQ(1, t.erase(0));
  EXPECT_FALSE(t.contains(0));
}

TYPED_TEST(SooTest, Contains2) {
  TypeParam t;

  EXPECT_TRUE(t.insert(0).second);
  EXPECT_TRUE(t.contains(0));
  EXPECT_FALSE(t.contains(1));

  t.clear();
  EXPECT_FALSE(t.contains(0));

  EXPECT_TRUE(t.insert(0).second);
  EXPECT_TRUE(t.contains(0));
}

// Returns the largest m such that a table with m elements has the same number
// of buckets as a table with n elements.
size_t MaxDensitySize(size_t n) {
  IntTable t;
  t.reserve(n);
  for (size_t i = 0; i != n; ++i) t.emplace(i);
  const size_t c = t.bucket_count();
  while (c == t.bucket_count()) t.emplace(n++);
  return t.size() - 1;
}

TYPED_TEST(ExtendedSooTest, InsertEraseStressTest) {
  TypeParam t;
  const size_t kMinElementCount = 50;
  std::deque<int> keys;
  size_t i = 0;
  for (; i < MaxDensitySize(kMinElementCount); ++i) {
    t.emplace(static_cast<int64_t>(i));
    keys.push_back(i);
  }
  const size_t kNumIterations = 20000;
  for (; i < kNumIterations; ++i) {
    ASSERT_EQ(1, t.erase(keys.front()));
    keys.pop_front();
    t.emplace(static_cast<int64_t>(i));
    keys.push_back(i);
  }
}

TEST(Table, InsertOverloads) {
  StringTable t;
  // These should all trigger the insert(init_type) overload.
  t.insert({{}, {}});
  t.insert({"ABC", {}});
  t.insert({"DEF", "!!!"});

  EXPECT_THAT(t, UnorderedElementsAre(Pair("", ""), Pair("ABC", ""),
                                      Pair("DEF", "!!!")));
}

struct CopyTracker {
  static inline int num_copies = 0;
  CopyTracker() = default;
  CopyTracker(const CopyTracker&) { ++num_copies; }
  CopyTracker(CopyTracker&&) = default;

  bool operator==(const CopyTracker&) const { return true; }

  template <typename H>
  friend H AbslHashValue(H h, const CopyTracker&) {
    return H::combine(std::move(h));
  }
};

struct MoveTracker {
  static inline int num_destructions = 0;
  static inline int num_moves = 0;
  ~MoveTracker() { ++num_destructions; }
  MoveTracker() = default;
  MoveTracker(const MoveTracker&) = default;
  MoveTracker(MoveTracker&&) { ++num_moves; }

  bool operator==(const MoveTracker&) const { return true; }

  template <typename H>
  friend H AbslHashValue(H h, const MoveTracker&) {
    return H::combine(std::move(h));
  }
};

TEST(Table, InsertDoesNotAccidentallyCopy) {
  CopyTracker::num_copies = 0;
  {
    ValueTable<CopyTracker> tc;
    EXPECT_TRUE(tc.insert(CopyTracker()).second);
    tc.insert(tc.end(), CopyTracker());
  }
  EXPECT_EQ(CopyTracker::num_copies, 0);

  int num_default_constructs = 0;
  MoveTracker::num_moves = 0;
  MoveTracker::num_destructions = 0;
  {
    ValueTable<MoveTracker> tm;
    EXPECT_TRUE(tm.insert((++num_default_constructs, MoveTracker())).second);
    tm.insert(tm.end(), (++num_default_constructs, MoveTracker()));
  }
  EXPECT_EQ(MoveTracker::num_destructions - num_default_constructs,
            MoveTracker::num_moves);
}

TEST(Table, InsertWithMovesCollapsedIntoCopy) {
  {
    ValueTable<std::string_view> t;
    EXPECT_TRUE(t.insert(std::string_view("a")).second);
    EXPECT_EQ(*t.insert(t.end(), std::string_view("b")), "b");
  }
  {
    ValueTable<std::array<int, 2>> t;
    EXPECT_TRUE(t.insert(std::array<int, 2>{1, 2}).second);
    EXPECT_EQ(*t.insert(t.end(), std::array<int, 2>{3, 4}),
              (std::array<int, 2>{3, 4}));
  }
  {
    ValueTable<std::optional<int>> t;
    EXPECT_TRUE(t.insert(std::optional<int>(1)).second);
    EXPECT_EQ(*t.insert(t.end(), std::optional<int>(2)), 2);
  }
  {
    ValueTable<std::pair<int, int>> t;
    EXPECT_TRUE(t.insert(std::pair<int, int>{1, 2}).second);
    EXPECT_EQ(*t.insert(t.end(), std::pair<int, int>{3, 4}),
              (std::pair<int, int>{3, 4}));
  }
  {
    ValueTable<std::tuple<int, int>> t;
    EXPECT_TRUE(t.insert(std::tuple<int, int>{1, 2}).second);
    EXPECT_EQ(*t.insert(t.end(), std::tuple<int, int>{3, 4}),
              (std::tuple<int, int>{3, 4}));
  }
  {
    ValueTable<std::variant<int, double>> t;
    EXPECT_TRUE(t.insert(std::variant<int, double>{1}).second);
    EXPECT_EQ(*t.insert(t.end(), std::variant<int, double>{2.5}),
              (std::variant<int, double>{2.5}));
  }
}

TYPED_TEST(SooTest, LargeTable) {
  TypeParam t;
  for (int64_t i = 0; i != 10000; ++i) {
    t.emplace(i << 40);
    ASSERT_EQ(t.size(), i + 1);
  }
  for (int64_t i = 0; i != 10000; ++i)
    ASSERT_EQ(i << 40, static_cast<int64_t>(*t.find(i << 40)));
}

// Timeout if copy is quadratic as it was in Rust. See b/34756399.
TYPED_TEST(SooTest, EnsureNonQuadraticAsInRust) {
  static const ptrdiff_t kLargeSize = 1 << 15;

  TypeParam t;
  for (ptrdiff_t i = 0; i != kLargeSize; ++i) {
    t.insert(i);
  }

  // If this is quadratic, the test will timeout.
  TypeParam t2;
  for (const auto& entry : t) t2.insert(entry);
}

TYPED_TEST(SooTest, ClearBug) {
  if (SwisstableGenerationsEnabled()) {
    GTEST_SKIP() << "Generations being enabled causes extra rehashes.";
  }

  TypeParam t;
  constexpr size_t capacity = container_internal::Group::kWidth - 1;
  constexpr ptrdiff_t max_size = static_cast<ptrdiff_t>(capacity / 2 + 1);
  for (ptrdiff_t i = 0; i < max_size; ++i) {
    t.insert(i);
  }
  ASSERT_EQ(capacity, t.capacity());
  intptr_t original = reinterpret_cast<intptr_t>(&*t.find(2));
  t.erase(t.begin(), t.end());
  ASSERT_EQ(capacity, t.capacity());
  for (ptrdiff_t i = 0; i < max_size; ++i) {
    t.insert(i);
  }
  ASSERT_EQ(capacity, t.capacity());
  intptr_t second = reinterpret_cast<intptr_t>(&*t.find(2));
  // We are checking that original and second are close enough to each other
  // that they are probably still in the same group.  This is not strictly
  // guaranteed.
  EXPECT_LT(static_cast<size_t>(std::abs(original - second)),
            capacity * sizeof(typename TypeParam::value_type));
}

TYPED_TEST(SooTest, Erase) {
  TypeParam t;
  EXPECT_TRUE(t.find(0) == t.end());
  auto res = t.emplace(0);
  EXPECT_TRUE(res.second);
  EXPECT_EQ(1, t.size());
  t.erase(res.first);
  EXPECT_EQ(0, t.size());
  EXPECT_TRUE(t.find(0) == t.end());
}

TYPED_TEST(SooTest, EraseMaintainsValidIterator) {
  TypeParam t;
  const int kNumElements = 100;
  for (int i = 0; i < kNumElements; i++) {
    EXPECT_TRUE(t.emplace(i).second);
  }
  EXPECT_EQ(t.size(), kNumElements);

  int num_erase_calls = 0;
  auto it = t.begin();
  while (it != t.end()) {
    t.erase(it++);
    num_erase_calls++;
  }

  EXPECT_TRUE(t.empty());
  EXPECT_EQ(num_erase_calls, kNumElements);
}

TYPED_TEST(SooTest, EraseBeginEnd) {
  TypeParam t;
  for (int i = 0; i < 10; ++i) t.insert(i);
  EXPECT_EQ(t.size(), 10);
  t.erase(t.begin(), t.end());
  EXPECT_EQ(t.size(), 0);
}

TYPED_TEST(SooTest, Clear) {
  TypeParam t;
  EXPECT_TRUE(t.find(0) == t.end());
  t.clear();
  EXPECT_TRUE(t.find(0) == t.end());
  auto res = t.emplace(0);
  EXPECT_TRUE(res.second);
  EXPECT_EQ(1, t.size());
  t.clear();
  EXPECT_EQ(0, t.size());
  EXPECT_TRUE(t.find(0) == t.end());
}

TYPED_TEST(SooTest, Swap) {
  TypeParam t;
  EXPECT_TRUE(t.find(0) == t.end());
  auto res = t.emplace(0);
  EXPECT_TRUE(res.second);
  EXPECT_EQ(1, t.size());
  TypeParam u;
  t.swap(u);
  EXPECT_EQ(0, t.size());
  EXPECT_EQ(1, u.size());
  EXPECT_TRUE(t.find(0) == t.end());
  EXPECT_THAT(*u.find(0), 0);
}

TYPED_TEST(SooTest, Rehash) {
  TypeParam t;
  EXPECT_TRUE(t.find(0) == t.end());
  t.emplace(0);
  t.emplace(1);
  EXPECT_EQ(2, t.size());
  t.rehash(128);
  EXPECT_EQ(2, t.size());
  EXPECT_THAT(*t.find(0), 0);
  EXPECT_THAT(*t.find(1), 1);
}

TYPED_TEST(SooTest, RehashDoesNotRehashWhenNotNecessary) {
  TypeParam t;
  t.emplace(0);
  t.emplace(1);
  auto* p = &*t.find(0);
  t.rehash(1);
  EXPECT_EQ(p, &*t.find(0));
}

TYPED_TEST(SooTest, RehashZeroForcesRehash) {
  TypeParam t;
  t.emplace(0);
  t.emplace(1);
  auto* p = &*t.find(0);
  t.rehash(0);
  EXPECT_NE(p, &*t.find(0));
}

TYPED_TEST(SooTest, CopyConstruct) {
  TypeParam t;
  t.emplace(0);
  EXPECT_EQ(1, t.size());
  {
    TypeParam u(t);
    EXPECT_EQ(1, u.size());
    EXPECT_THAT(*u.find(0), 0);
  }
  {
    TypeParam u{t};
    EXPECT_EQ(1, u.size());
    EXPECT_THAT(*u.find(0), 0);
  }
  {
    TypeParam u = t;
    EXPECT_EQ(1, u.size());
    EXPECT_THAT(*u.find(0), 0);
  }
}

TYPED_TEST(SooTest, CopyAssignment) {
  std::vector<size_t> sizes = {0, 1, 7, 25};
  for (size_t source_size : sizes) {
    for (size_t target_size : sizes) {
      SCOPED_TRACE(absl::StrCat("source_size: ", source_size,
                                " target_size: ", target_size));
      TypeParam source;
      std::vector<int> source_elements;
      for (size_t i = 0; i < source_size; ++i) {
        source.emplace(static_cast<int>(i) * 2);
        source_elements.push_back(static_cast<int>(i) * 2);
      }
      TypeParam target;
      for (size_t i = 0; i < target_size; ++i) {
        target.emplace(static_cast<int>(i) * 3);
      }
      target = source;
      ASSERT_EQ(target.size(), source_size);
      ASSERT_THAT(target, UnorderedElementsAreArray(source_elements));
    }
  }
}

TYPED_TEST(SooTest, CopyConstructWithSampling) {
  SetSamplingRateTo1Percent();
  for (int i = 0; i < 10000; ++i) {
    TypeParam t;
    t.emplace(0);
    EXPECT_EQ(1, t.size());
    {
      TypeParam u(t);
      EXPECT_EQ(1, u.size());
      EXPECT_THAT(*u.find(0), 0);
    }
  }
}

TYPED_TEST(SooTest, CopyDifferentSizes) {
  TypeParam t;

  for (int i = 0; i < 100; ++i) {
    t.emplace(i);
    TypeParam c = t;
    for (int j = 0; j <= i; ++j) {
      ASSERT_TRUE(c.find(j) != c.end()) << "i=" << i << " j=" << j;
    }
    // Testing find miss to verify that table is not full.
    ASSERT_TRUE(c.find(-1) == c.end());
  }
}

TYPED_TEST(ExtendedSooTest, CopyDifferentSizesWithReserve) {
  for (size_t size = 0; size < 153; ++size) {
    SCOPED_TRACE(absl::StrCat("size: ", size));
    TypeParam t;
    t.reserve(size);
    for (size_t i = 0; i < size; ++i) {
      ASSERT_TRUE(t.insert(static_cast<int>(i)).second) << i;
    }
    auto t2 = t;
    ASSERT_EQ(t2.size(), size);
    for (size_t i = 0; i < size; ++i) {
      ASSERT_TRUE(t2.contains(static_cast<int>(i))) << i;
    }
    ASSERT_TRUE(t2.insert(static_cast<int>(size)).second);
    ASSERT_EQ(t2.size(), size + 1);
    ASSERT_TRUE(t2.contains(static_cast<int>(size)));
  }
}

TYPED_TEST(SooTest, CopyDifferentCapacities) {
  for (int cap = 1; cap < 100; cap = cap * 2 + 1) {
    TypeParam t;
    t.reserve(static_cast<size_t>(cap));
    for (int i = 0; i <= cap; ++i) {
      t.emplace(i);
      if (i != cap && i % 5 != 0) {
        continue;
      }
      TypeParam c = t;
      for (int j = 0; j <= i; ++j) {
        ASSERT_TRUE(c.find(j) != c.end())
            << "cap=" << cap << " i=" << i << " j=" << j;
      }
      // Testing find miss to verify that table is not full.
      ASSERT_TRUE(c.find(-1) == c.end());
    }
  }
}

// Invalid iterator use can trigger crashes or invalidated iterator assertions.
testing::Matcher<const std::string&> InvalidIteratorMatcher() {
  return AnyOf(HasSubstr("invalidated iterator"), HasSubstr("Invalid iterator"),
               HasSubstr("invalid iterator"),
               HasSubstr("CrashIfIteratorIsInvalid"));
}

TYPED_TEST(SooTest, NumDeletedRegression) {
  TypeParam t;
  t.emplace(0);
  t.erase(t.find(0));
  // construct over a deleted slot.
  t.emplace(0);
  t.clear();
}

TYPED_TEST(SooTest, FindFullDeletedRegression) {
  TypeParam t;
  for (int i = 0; i < 1000; ++i) {
    t.emplace(i);
    t.erase(t.find(i));
  }
  EXPECT_EQ(0, t.size());
}

TYPED_TEST(SooTest, ReplacingDeletedSlotDoesNotRehash) {
  // We need to disable hashtablez to avoid issues related to SOO and sampling.
  DisableSampling();

  size_t n;
  {
    // Compute n such that n is the maximum number of elements before rehash.
    TypeParam t;
    t.emplace(0);
    size_t c = t.bucket_count();
    for (n = 1; c == t.bucket_count(); ++n) {
      t.emplace(static_cast<int64_t>(n));
    }
    --n;
  }
  TypeParam t;
  t.rehash(n);
  const size_t c = t.bucket_count();
  for (size_t i = 0; i != n; ++i) t.emplace(static_cast<int64_t>(i));
  EXPECT_EQ(c, t.bucket_count()) << "rehashing threshold = " << n;
  t.erase(0);
  t.emplace(0);
  EXPECT_EQ(c, t.bucket_count()) << "rehashing threshold = " << n;
}

TYPED_TEST(SooTest, HintInsert) {
  TypeParam t = {1, 2, 3};
  auto node = t.extract(1);
  EXPECT_THAT(t, UnorderedElementsAre(2, 3));
  auto it = t.insert(t.begin(), std::move(node));
  EXPECT_THAT(t, UnorderedElementsAre(1, 2, 3));
  EXPECT_EQ(*it, 1);
  EXPECT_FALSE(node);  // NOLINT(bugprone-use-after-move)

  node = t.extract(2);
  EXPECT_THAT(t, UnorderedElementsAre(1, 3));
  // reinsert 2 to make the next insert fail.
  t.insert(2);
  EXPECT_THAT(t, UnorderedElementsAre(1, 2, 3));
  it = t.insert(t.begin(), std::move(node));
  EXPECT_EQ(*it, 2);
  // The node was not emptied by the insert call.
  EXPECT_TRUE(node);  // NOLINT(bugprone-use-after-move)
}

TYPED_TEST(SooTest, RehashZeroForSmallTable) {
  // We need to disable hashtablez to avoid issues related to SOO and sampling.
  DisableSampling();

  TypeParam t{0};
  EXPECT_EQ(t.capacity(), 1);
  t.rehash(0);
  EXPECT_EQ(t.capacity(), 1);
  EXPECT_TRUE(t.contains(0));
  t.insert(1);
  EXPECT_EQ(t.capacity(), NextCapacity(1));
  EXPECT_TRUE(t.contains(0));
  EXPECT_TRUE(t.contains(1));
}

TYPED_TEST(SooTest, RangeConstructorReservation) {
  // We need to disable hashtablez to avoid issues related to SOO and sampling.
  DisableSampling();

  constexpr int kMaxSize = 25;
  std::vector<int> v;
  for (int size = 1; size <= kMaxSize; ++size) {
    v.push_back(size);
    TypeParam t(v.begin(), v.end());
    EXPECT_THAT(t, UnorderedElementsAreArray(v));
    size_t capacity = t.capacity();
    t.insert(size + 1);
    auto expected_array = v;
    expected_array.push_back(size + 1);
    EXPECT_THAT(t, UnorderedElementsAreArray(expected_array));
    // Single group tables are making exact reservation.
    if (static_cast<size_t>(size) <= CapacityToGrowth(Group::kWidth - 1)) {
      EXPECT_GT(t.capacity(), capacity);
    }
  }
  v.clear();
  v.push_back(0);
  TypeParam t(v.begin(), v.end(), /*reservation_size=*/10);
  EXPECT_GT(t.capacity(), 7);
  EXPECT_THAT(t, UnorderedElementsAreArray(v));
}

template <typename T>
T MakeSimpleTable(size_t size, bool do_reserve) {
  T t;
  if (do_reserve) t.reserve(size);
  while (t.size() < size) t.insert(static_cast<int64_t>(t.size()));
  return t;
}

template <typename T>
std::vector<int> OrderOfIteration(const T& t) {
  std::vector<int> res;
  for (auto i : t) res.push_back(static_cast<int>(i));
  return res;
}

// Generate irrelevant seeds to avoid being stuck in the same last bit
// in seed.
void GenerateIrrelevantSeeds(int cnt) {
  for (int i = cnt % 17; i > 0; --i) {
    NextHashTableSeed();
  }
}

template <class TableType>
class IterationOrderTest : public testing::Test {};

struct CustomHashIntTable
    : raw_hash_set<IntPolicy, std::hash<int64_t>> {
  using Base = typename CustomHashIntTable::raw_hash_set;
  using Base::Base;
};

using IterationOrderTypes =
    ::testing::Types<SooIntTable, NonSooIntTable, CustomHashIntTable>;
TYPED_TEST_SUITE(IterationOrderTest, IterationOrderTypes);

// These IterationOrderChanges tests depend on non-deterministic behavior.
// We are injecting non-determinism to the table.
// We have to retry enough times to make sure that the seed changes in bits that
// matter for the iteration order.
TYPED_TEST(IterationOrderTest, IterationOrderChangesByInstance) {
  DisableSampling();  // We do not want test to pass only because of sampling.
  for (bool do_reserve : {false, true}) {
    for (size_t size : {2u, 6u, 12u, 20u, 200u}) {
      SCOPED_TRACE(absl::StrCat("size: ", size, " do_reserve: ", do_reserve));
      const auto reference_table = MakeSimpleTable<TypeParam>(size, do_reserve);
      const auto reference = OrderOfIteration(reference_table);

      bool found_difference = false;
      for (int i = 0; !found_difference && i < 500; ++i) {
        auto new_table = MakeSimpleTable<TypeParam>(size, do_reserve);
        found_difference = OrderOfIteration(new_table) != reference;
        GenerateIrrelevantSeeds(i);
      }
      if (!found_difference) {
        FAIL() << "Iteration order remained the same across many attempts.";
      }
    }
  }
}

TYPED_TEST(IterationOrderTest, IterationOrderChangesOnRehash) {
  DisableSampling();  // We do not want test to pass only because of sampling.

  // We test different sizes with many small numbers, because small table
  // resize has a different codepath.
  // Note: iteration order for size() <= 1 is always the same.
  for (bool do_reserve : {false, true}) {
    for (size_t size : {2u, 3u, 6u, 7u, 12u, 15u, 20u, 50u}) {
      for (size_t rehash_size : {
               size_t{0},  // Force rehash is guaranteed.
               size * 10   // Rehash to the larger capacity is guaranteed.
           }) {
        SCOPED_TRACE(absl::StrCat("size: ", size, " rehash_size: ", rehash_size,
                                  " do_reserve: ", do_reserve));
        bool ok = false;
        auto t = MakeSimpleTable<TypeParam>(size, do_reserve);
        const size_t original_capacity = t.capacity();
        auto reference = OrderOfIteration(t);
        for (int i = 0; i < 500; ++i) {
          if (i > 0 && rehash_size != 0) {
            // Rehash back to original size.
            t.rehash(0);
            ASSERT_EQ(t.capacity(), original_capacity);
            reference = OrderOfIteration(t);
          }
          // Force rehash.
          t.rehash(rehash_size);
          auto trial = OrderOfIteration(t);
          if (trial != reference) {
            // We are done.
            ok = true;
            break;
          }
          GenerateIrrelevantSeeds(i);
        }
        EXPECT_TRUE(ok)
            << "Iteration order remained the same across many attempts " << size
            << "->" << rehash_size << ".";
      }
    }
  }
}

// Verify that pointers are invalidated as soon as a second element is inserted.
// This prevents dependency on pointer stability on small tables.
TYPED_TEST(SooTest, UnstablePointers) {
  // We need to disable hashtablez to avoid issues related to SOO and sampling.
  DisableSampling();

  TypeParam table;

  const auto addr = [&](int i) {
    return reinterpret_cast<uintptr_t>(&*table.find(i));
  };

  table.insert(0);
  const uintptr_t old_ptr = addr(0);

  // This causes a rehash.
  table.insert(1);

  EXPECT_NE(old_ptr, addr(0));
}

TYPED_TEST(SooTest, IteratorInvalidAssertsEqualityOperator) {
  if (!IsAssertEnabled() && !SwisstableGenerationsEnabled())
    GTEST_SKIP() << "Assertions not enabled.";

  // We need to disable hashtablez to avoid issues related to SOO and sampling.
  DisableSampling();

  TypeParam t;
  t.insert(1);
  t.insert(2);
  t.insert(3);
  auto iter1 = t.begin();
  auto iter2 = std::next(iter1);
  ASSERT_NE(iter1, t.end());
  ASSERT_NE(iter2, t.end());
  t.erase(iter1);
  // Extra simple "regexp" as regexp support is highly varied across platforms.
  const char* const kErasedDeathMessage =
      SwisstableGenerationsEnabled()
          ? "Invalid iterator comparison.*was likely erased"
          : "Invalid iterator comparison.*might have been erased.*config=asan";
  EXPECT_DEATH_IF_SUPPORTED(void(iter1 == iter2), kErasedDeathMessage);
  EXPECT_DEATH_IF_SUPPORTED(void(iter2 != iter1), kErasedDeathMessage);
  t.erase(iter2);
  EXPECT_DEATH_IF_SUPPORTED(void(iter1 == iter2), kErasedDeathMessage);

  TypeParam t1, t2;
  t1.insert(0);
  t2.insert(0);
  iter1 = t1.begin();
  iter2 = t2.begin();
  const char* const kContainerDiffDeathMessage =
      SwisstableGenerationsEnabled()
          ? "Invalid iterator comparison.*iterators from different.* hashtables"
          : "Invalid iterator comparison.*may be from different "
            ".*containers.*config=asan";
  EXPECT_DEATH_IF_SUPPORTED(void(iter1 == iter2), kContainerDiffDeathMessage);
  EXPECT_DEATH_IF_SUPPORTED(void(iter2 == iter1), kContainerDiffDeathMessage);
}

TYPED_TEST(SooTest, IteratorInvalidAssertsEqualityOperatorRehash) {
  if (!IsAssertEnabled() && !SwisstableGenerationsEnabled())
    GTEST_SKIP() << "Assertions not enabled.";
#ifdef ABSL_HAVE_THREAD_SANITIZER
  GTEST_SKIP() << "ThreadSanitizer test runs fail on use-after-free even in "
                  "EXPECT_DEATH.";
#endif

  TypeParam t;
  t.insert(0);
  auto iter = t.begin();

  // Trigger a rehash in t.
  for (int i = 0; i < 10; ++i) t.insert(i);

  EXPECT_DEATH_IF_SUPPORTED(void(iter == t.begin()), InvalidIteratorMatcher());
}

TYPED_TEST(SooTest, IteratorInvalidAssertsEqualityOperatorMovedFrom) {
  if (!SwisstableGenerationsEnabled())
    GTEST_SKIP() << "Generations not enabled.";

  TypeParam t;
  for (int i = 0; i < 10; ++i) t.insert(i);
  auto iter = t.begin();

  TypeParam t2 = std::move(t);

  EXPECT_DEATH_IF_SUPPORTED(void(iter == t2.begin()), InvalidIteratorMatcher());
}


TYPED_TEST(SooTest, ReservedGrowthUpdatesWhenTableDoesntGrow) {
  TypeParam t;
  for (int i = 0; i < 8; ++i) t.insert(i);
  // Want to insert twice without invalidating iterators so reserve.
  const size_t cap = t.capacity();
  t.reserve(t.size() + 2);
  // We want to be testing the case in which the reserve doesn't grow the table.
  ASSERT_EQ(cap, t.capacity());
  auto it = t.find(0);
  t.insert(100);
  t.insert(200);
  // `it` shouldn't have been invalidated.
  EXPECT_EQ(*it, 0);
}

TYPED_TEST(SooTest, EraseIfAll) {
  auto pred = [](const auto&) { return true; };
  for (int size = 0; size < 100; ++size) {
    TypeParam t;
    for (int i = 0; i < size; ++i) t.insert(i);
    absl::container_internal::EraseIf(pred, &t);
    ASSERT_EQ(t.size(), 0);
  }
}

TYPED_TEST(SooTest, EraseIfNone) {
  auto pred = [](const auto&) { return false; };
  TypeParam t;
  for (size_t size = 0; size < 100; ++size) {
    absl::container_internal::EraseIf(pred, &t);
    ASSERT_EQ(t.size(), size);
    t.insert(static_cast<int64_t>(size));
  }
}

TYPED_TEST(SooTest, EraseIfPartial) {
  for (int mod : {0, 1}) {
    auto pred = [&](const auto& x) {
      return static_cast<int64_t>(x) % 2 == mod;
    };
    for (int size = 0; size < 100; ++size) {
      SCOPED_TRACE(absl::StrCat(mod, " ", size));
      TypeParam t;
      std::vector<int64_t> expected;
      for (int i = 0; i < size; ++i) {
        t.insert(i);
        if (i % 2 != mod) {
          expected.push_back(i);
        }
      }
      absl::container_internal::EraseIf(pred, &t);
      ASSERT_THAT(t, testing::UnorderedElementsAreArray(expected));
    }
  }
}

TYPED_TEST(SooTest, ForEach) {
  TypeParam t;
  std::vector<int64_t> expected;
  for (int size = 0; size < 100; ++size) {
    SCOPED_TRACE(size);
    {
      SCOPED_TRACE("mutable iteration");
      std::vector<int64_t> actual;
      auto f = [&](auto& x) { actual.push_back(static_cast<int64_t>(x)); };
      absl::container_internal::ForEach(f, &t);
      ASSERT_THAT(actual, testing::UnorderedElementsAreArray(expected));
    }
    {
      SCOPED_TRACE("const iteration");
      std::vector<int64_t> actual;
      auto f = [&](auto& x) {
        static_assert(std::is_const_v<std::remove_reference_t<decltype(x)>>,
                      "no mutable values should be passed to const ForEach");
        actual.push_back(static_cast<int64_t>(x));
      };
      const auto& ct = t;
      absl::container_internal::ForEach(f, &ct);
      ASSERT_THAT(actual, testing::UnorderedElementsAreArray(expected));
    }
    t.insert(size);
    expected.push_back(size);
  }
}

TEST(Table, ForEachMutate) {
  StringTable t;
  using ValueType = StringTable::value_type;
  std::vector<ValueType> expected;
  for (int size = 0; size < 100; ++size) {
    SCOPED_TRACE(size);
    std::vector<ValueType> actual;
    auto f = [&](ValueType& x) {
      actual.push_back(x);
      x.second += 'a';
    };
    absl::container_internal::ForEach(f, &t);
    ASSERT_THAT(actual, testing::UnorderedElementsAreArray(expected));
    for (ValueType& v : expected) {
      v.second += 'a';
    }
    ASSERT_THAT(t, testing::UnorderedElementsAreArray(expected));
    t.emplace(std::to_string(size), std::to_string(size));
    expected.emplace_back(std::to_string(size), std::to_string(size));
  }
}

TYPED_TEST(SooTest, EraseIfReentryDeath) {
  if (!IsAssertEnabled()) GTEST_SKIP() << "Assertions not enabled.";

  auto erase_if_with_removal_reentrance = [](size_t reserve_size) {
    TypeParam t;
    t.reserve(reserve_size);
    int64_t first_value = -1;
    t.insert(1024);
    t.insert(5078);
    auto pred = [&](const auto& x) {
      if (first_value == -1) {
        first_value = static_cast<int64_t>(x);
        return false;
      }
      // We erase on second call to `pred` to reduce the chance that assertion
      // will happen in IterateOverFullSlots.
      t.erase(first_value);
      return true;
    };
    absl::container_internal::EraseIf(pred, &t);
  };
  // Removal will likely happen in a different group.
  EXPECT_DEATH_IF_SUPPORTED(erase_if_with_removal_reentrance(1024 * 16),
                            "hash table was modified unexpectedly");
  // Removal will happen in the same group.
  EXPECT_DEATH_IF_SUPPORTED(
      erase_if_with_removal_reentrance(CapacityToGrowth(Group::kWidth - 1)),
      "hash table was modified unexpectedly");
}

// This test is useful to test soo branch.
TYPED_TEST(SooTest, EraseIfReentrySingleElementDeath) {
  if (!IsAssertEnabled()) GTEST_SKIP() << "Assertions not enabled.";

  auto erase_if_with_removal_reentrance = []() {
    TypeParam t;
    t.insert(1024);
    auto pred = [&](const auto& x) {
      // We erase ourselves in order to confuse the erase_if.
      t.erase(static_cast<int64_t>(x));
      return false;
    };
    absl::container_internal::EraseIf(pred, &t);
  };
  EXPECT_DEATH_IF_SUPPORTED(erase_if_with_removal_reentrance(),
                            "hash table was modified unexpectedly");
}

template <class TableType>
class SmallTableResizeTest : public testing::Test {};

using SmallTableTypes = ::testing::Types<
    IntTable, TransferableIntTable, SooIntTable,
    // int8
    ValueTable<int8_t, /*kTransferable=*/true>,
    ValueTable<int8_t, /*kTransferable=*/false>,
    // int16
    ValueTable<int16_t, /*kTransferable=*/true>,
    // int32
    ValueTable<int32_t, /*kTransferable=*/true>,
    // int128
    ValueTable<SizedValue<16>, /*kTransferable=*/true>,
    ValueTable<SizedValue<24>, /*kTransferable=*/true>,
    ValueTable<SizedValue<32>, /*kTransferable=*/true>,
    // Special tables.
    MinimumAlignmentUint8Table, CustomAllocIntTable, ChangingSizeAllocIntTable,
    BadTable,
    // alignment 1, size 2.
    ValueTable<AlignedValue<uint8_t, 2>, /*kTransferable=*/true>,
    // alignment 1, size 7.
    ValueTable<AlignedValue<uint8_t, 7>, /*kTransferable=*/true>,
    ValueTable<AlignedValue<uint8_t, 7>, /*kTransferable=*/false>,
    // alignment 2, size 6.
    ValueTable<AlignedValue<uint16_t, 3>, /*kTransferable=*/true>>;
TYPED_TEST_SUITE(SmallTableResizeTest, SmallTableTypes);

TYPED_TEST(SmallTableResizeTest, InsertIntoSmallTable) {
  TypeParam t;
  for (int i = 0; i < 32; ++i) {
    t.insert(i);
    ASSERT_EQ(t.size(), i + 1);
    for (int j = 0; j < i + 1; ++j) {
      ASSERT_TRUE(t.find(j) != t.end());
      EXPECT_EQ(*t.find(j), j);
    }
  }
}

TYPED_TEST(SmallTableResizeTest, ResizeGrowSmallTables) {
  for (int source_size = 0; source_size < 32; ++source_size) {
    for (int target_size = source_size; target_size < 32; ++target_size) {
      for (bool rehash : {false, true}) {
        SCOPED_TRACE(absl::StrCat("source_size: ", source_size,
                                  ", target_size: ", target_size,
                                  ", rehash: ", rehash));
        TypeParam t;
        for (int i = 0; i < source_size; ++i) {
          t.insert(i);
        }
        if (rehash) {
          t.rehash(static_cast<size_t>(target_size));
        } else {
          t.reserve(static_cast<size_t>(target_size));
        }
        for (int i = 0; i < source_size; ++i) {
          ASSERT_TRUE(t.contains(i));
          EXPECT_EQ(*t.find(static_cast<int>(i)), static_cast<int>(i));
        }
      }
    }
  }
}

TYPED_TEST(SmallTableResizeTest, ResizeReduceSmallTables) {
  DisableSampling();
  for (size_t source_size = 0; source_size < 32; ++source_size) {
    for (size_t target_size = 0; target_size <= source_size; ++target_size) {
      TypeParam t;
      size_t inserted_count = std::min<size_t>(source_size, 5);
      for (size_t i = 0; i < inserted_count; ++i) {
        t.insert(static_cast<int>(i));
      }
      const size_t minimum_capacity = t.capacity();
      t.reserve(source_size);
      t.rehash(target_size);
      if (target_size == 0) {
        EXPECT_EQ(t.capacity(), minimum_capacity)
            << "rehash(0) must resize to the minimum capacity";
      }
      for (size_t i = 0; i < inserted_count; ++i) {
        ASSERT_TRUE(t.find(static_cast<int>(i)) != t.end());
        EXPECT_EQ(*t.find(static_cast<int>(i)), static_cast<int>(i));
      }
    }
  }
}

extern const char kLazyEmplaceKey[];

TEST(Table, LazyEmplace) {
  StringTable t;
  bool called = false;
  auto it =
      t.lazy_emplace(kLazyEmplaceKey, [&](const StringTable::constructor& f) {
        called = true;
        f("abc", "ABC");
      });
  EXPECT_TRUE(called);
  EXPECT_THAT(*it, Pair("abc", "ABC"));
  called = false;
  it = t.lazy_emplace(kLazyEmplaceKey, [&](const StringTable::constructor& f) {
    called = true;
    f("abc", "DEF");
  });
  EXPECT_FALSE(called);
  EXPECT_THAT(*it, Pair("abc", "ABC"));
}

const char kLazyEmplaceKey[] = "abc";

int decompose_constructed;
int decompose_copy_constructed;
int decompose_copy_assigned;
int decompose_move_constructed;
int decompose_move_assigned;
struct DecomposeType {
  DecomposeType(int i = 0) : i(i) {  // NOLINT
    ++decompose_constructed;
  }

  explicit DecomposeType(const char* d) : DecomposeType(*d) {}

  DecomposeType(const DecomposeType& other) : i(other.i) {
    ++decompose_copy_constructed;
  }
  DecomposeType& operator=(const DecomposeType& other) {
    ++decompose_copy_assigned;
    i = other.i;
    return *this;
  }
  DecomposeType(DecomposeType&& other) : i(other.i) {
    ++decompose_move_constructed;
  }
  DecomposeType& operator=(DecomposeType&& other) {
    ++decompose_move_assigned;
    i = other.i;
    return *this;
  }

  friend bool operator==(const DecomposeType& a, const DecomposeType& b) {
    return a.i == b.i;
  }

  template <typename H>
  friend H AbslHashValue(H h, const DecomposeType& d) {
    return H::combine(std::move(h), d.i);
  }

  int i;
};

struct DecomposeHash {
  using is_transparent = void;
  size_t operator()(const DecomposeType& a) const { return a.i; }
  size_t operator()(int a) const { return a; }
  size_t operator()(const char* a) const { return *a; }
};

struct DecomposeEq {
  using is_transparent = void;
  bool operator()(const DecomposeType& a, const DecomposeType& b) const {
    return a.i == b.i;
  }
  bool operator()(const DecomposeType& a, int b) const { return a.i == b; }
  bool operator()(const DecomposeType& a, const char* b) const {
    return a.i == *b;
  }
};

struct DecomposePolicy {
  using slot_type = DecomposeType;
  using key_type = DecomposeType;
  using init_type = DecomposeType;

  using DefaultHash = void;
  using DefaultEq = void;
  using DefaultAlloc = void;

  template <typename T>
  static void construct(void*, DecomposeType* slot, T&& v) {
    ::new (slot) DecomposeType(std::forward<T>(v));
  }
  static void destroy(void*, DecomposeType* slot) { slot->~DecomposeType(); }
  static DecomposeType& element(slot_type* slot) { return *slot; }

  template <class F, class T>
  static auto apply(F&& f, const T& x) -> decltype(std::forward<F>(f)(x, x)) {
    return std::forward<F>(f)(x, x);
  }

  template <class Hash, bool kIsAbsl, size_t kSeedShift>
  static constexpr HashSlotFn get_hash_slot_fn() {
    return nullptr;
  }
};

template <typename Hash, typename Eq>
void TestDecompose(bool construct_three) {
  DecomposeType elem{0};
  const int one = 1;
  const char* three_p = "3";
  const auto& three = three_p;

  using DecomposeSet =
      raw_hash_set<DecomposePolicy, Hash, Eq, std::allocator<int>>;
  DecomposeSet set1;

  decompose_constructed = 0;
  int expected_constructed = 0;
  EXPECT_EQ(expected_constructed, decompose_constructed);
  set1.insert(elem);
  EXPECT_EQ(expected_constructed, decompose_constructed);
  set1.insert(1);
  EXPECT_EQ(++expected_constructed, decompose_constructed);
  set1.emplace("3");
  EXPECT_EQ(++expected_constructed, decompose_constructed);

  {  // insert(T&&) / insert(const T&) / insert(hint, ...)
    set1.insert(1);
    EXPECT_EQ(expected_constructed, decompose_constructed);
    set1.insert(one);
    EXPECT_EQ(expected_constructed, decompose_constructed);
    set1.insert(set1.begin(), 1);
    EXPECT_EQ(expected_constructed, decompose_constructed);
    set1.insert(set1.begin(), one);
    EXPECT_EQ(expected_constructed, decompose_constructed);
  }

  {  // insert(const init_type&) via derived type and reference_wrapper
    struct DerivedDecomposeType : DecomposeType {
      using DecomposeType::DecomposeType;
    };
    const DerivedDecomposeType derived(0);
    ++expected_constructed;
    EXPECT_FALSE(set1.insert(derived).second);
    EXPECT_EQ(set1.insert(set1.begin(), derived)->i, 0);
    EXPECT_FALSE(set1.insert(std::cref(elem)).second);
    EXPECT_NE(set1.find(derived), set1.end());
    EXPECT_EQ(expected_constructed, decompose_constructed);
  }

  {  // emplace(...)
    set1.emplace(1);
    EXPECT_EQ(expected_constructed, decompose_constructed);
    set1.emplace("3");
    expected_constructed += construct_three;
    EXPECT_EQ(expected_constructed, decompose_constructed);
    set1.emplace(one);
    EXPECT_EQ(expected_constructed, decompose_constructed);
    set1.emplace(three);
    expected_constructed += construct_three;
    EXPECT_EQ(expected_constructed, decompose_constructed);
  }

  {  // emplace_hint(...)
    set1.emplace_hint(set1.begin(), 1);
    EXPECT_EQ(expected_constructed, decompose_constructed);
    set1.emplace_hint(set1.begin(), "3");
    expected_constructed += construct_three;
    EXPECT_EQ(expected_constructed, decompose_constructed);
    set1.emplace_hint(set1.begin(), one);
    EXPECT_EQ(expected_constructed, decompose_constructed);
    set1.emplace_hint(set1.begin(), three);
    expected_constructed += construct_three;
    EXPECT_EQ(expected_constructed, decompose_constructed);
  }
}

template <typename Hash, typename Eq>
void TestDecomposeRangeInsert() {
  const int elem_vector_count = 256;
  std::vector<DecomposeType> elem_vector(elem_vector_count, DecomposeType{0});
  std::iota(elem_vector.begin(), elem_vector.end(), 0);

  using DecomposeSet =
      raw_hash_set<DecomposePolicy, Hash, Eq, std::allocator<int>>;

  decompose_copy_constructed = 0;
  decompose_copy_assigned = 0;
  decompose_move_constructed = 0;
  decompose_move_assigned = 0;
  int expected_copy_constructed = 0;
  int expected_move_constructed = 0;
  {  // raw_hash_set(first, last) with random-access iterators
    DecomposeSet set2(elem_vector.begin(), elem_vector.end());
    // Expect exactly one copy-constructor call for each element if no
    // rehashing is done.
    expected_copy_constructed += elem_vector_count;
    EXPECT_EQ(expected_copy_constructed, decompose_copy_constructed);
    EXPECT_EQ(expected_move_constructed, decompose_move_constructed);
    EXPECT_EQ(0, decompose_move_assigned);
    EXPECT_EQ(0, decompose_copy_assigned);
  }

  {  // raw_hash_set(first, last) with forward iterators
    std::list<DecomposeType> elem_list(elem_vector.begin(), elem_vector.end());
    expected_copy_constructed = decompose_copy_constructed;
    DecomposeSet set2(elem_list.begin(), elem_list.end());
    // Expect exactly N elements copied into set, expect at most 2*N elements
    // moving internally for all resizing needed (for a growth factor of 2).
    expected_copy_constructed += elem_vector_count;
    EXPECT_EQ(expected_copy_constructed, decompose_copy_constructed);
    expected_move_constructed += elem_vector_count;
    EXPECT_LT(expected_move_constructed, decompose_move_constructed);
    expected_move_constructed += elem_vector_count;
    EXPECT_GE(expected_move_constructed, decompose_move_constructed);
    EXPECT_EQ(0, decompose_move_assigned);
    EXPECT_EQ(0, decompose_copy_assigned);
  }

  {  // insert(first, last)
    DecomposeSet set2;
    set2.insert(elem_vector.begin(), elem_vector.end());
    // Expect exactly N elements copied into set, expect at most 2*N elements
    // moving internally for all resizing needed (for a growth factor of 2).
    const int expected_new_elements = elem_vector_count;
    const int expected_max_element_moves = 2 * elem_vector_count;
    expected_copy_constructed += expected_new_elements;
    EXPECT_EQ(expected_copy_constructed, decompose_copy_constructed);
    expected_move_constructed += expected_max_element_moves;
    EXPECT_GE(expected_move_constructed, decompose_move_constructed);
    EXPECT_EQ(0, decompose_move_assigned);
    EXPECT_EQ(0, decompose_copy_assigned);
  }
}

struct TransparentHashIntOverload {
  using is_transparent = void;
  size_t operator()(const DecomposeType& a) const {
    return static_cast<size_t>(a.i);
  }
  size_t operator()(int a) const { return static_cast<size_t>(a); }
};

struct TransparentEqIntOverload {
  using is_transparent = void;
  bool operator()(const DecomposeType& a, const DecomposeType& b) const {
    return a.i == b.i;
  }
  bool operator()(const DecomposeType& a, int b) const { return a.i == b; }
};

TEST(Table, Decompose) {
  TestDecompose<DecomposeHash, DecomposeEq>(false);
  TestDecompose<TransparentHashIntOverload, DecomposeEq>(true);
  TestDecompose<TransparentHashIntOverload, TransparentEqIntOverload>(true);
  TestDecompose<DecomposeHash, TransparentEqIntOverload>(true);
  TestDecompose<absl::TransparentHash<DecomposeType, int>,
                TransparentEqIntOverload>(true);
}

template <typename Hash, typename Eq>
void TestDecomposeNonTransparent() {
  using Set = raw_hash_set<DecomposePolicy, Hash, Eq, std::allocator<int>>;
  Set set;
  set.insert(DecomposeType{0});
  // Use multiples of 128 so keys also collide on H2 (low 7 bits) under
  // `DecomposeHash`.
  set.insert(DecomposeType{256});

  decompose_constructed = 0;
  // Miss converts once for lookup and constructs once in the slot.
  set.insert(128);
  EXPECT_EQ(decompose_constructed, 2);

  const int key = 128;
  auto check_hit = [&](absl::FunctionRef<void(Set&, int)> fn) {
    decompose_constructed = 0;
    fn(set, key);
    EXPECT_EQ(decompose_constructed, 1);
  };
  check_hit([](Set& s, int) { s.insert(128); });
  check_hit([](Set& s, int v) { s.insert(v); });
  check_hit([](Set& s, int) { s.insert(s.begin(), 128); });
  check_hit([](Set& s, int v) { s.insert(s.begin(), v); });
  check_hit([](Set& s, int) { s.emplace(128); });
  check_hit([](Set& s, int v) { s.emplace(v); });
  check_hit([](Set& s, int) { s.emplace_hint(s.begin(), 128); });
  check_hit([](Set& s, int v) { s.emplace_hint(s.begin(), v); });
}

TEST(Table, DecomposeNonTransparentSingleConversion) {
  struct NonTransparentHash {
    size_t operator()(const DecomposeType& a) const {
      // Force collisions so per-probe key conversions would increase the
      // construction count.
      return static_cast<size_t>(a.i) % 2;
    }
  };
  struct NonTransparentEq {
    bool operator()(const DecomposeType& a, const DecomposeType& b) const {
      return a.i == b.i;
    }
  };
  TestDecomposeNonTransparent<NonTransparentHash, DecomposeEq>();
  TestDecomposeNonTransparent<NonTransparentHash, NonTransparentEq>();
  TestDecomposeNonTransparent<DecomposeHash, NonTransparentEq>();
}

TEST(Table, EmplaceHeterogeneousKeyHitDoesNotMoveValue) {
  absl::flat_hash_map<int64_t, std::unique_ptr<int>> m;
  m.emplace(int64_t{1}, std::make_unique<int>(42));
  auto p = std::make_unique<int>(99);
  EXPECT_FALSE(m.emplace(1, std::move(p)).second);
  EXPECT_NE(p, nullptr);
  EXPECT_EQ(*m[1], 42);
}

TEST(Table, EmplaceExplicitlyConvertibleKeyWithOverloadedFunctors) {
  struct Key {
    int v;
  };
  struct ExplicitProxy {
    int v;
    int* conversions;
    explicit operator Key() const {
      ++*conversions;
      return Key{v};
    }
  };
  struct OverloadedHash {
    size_t operator()(const Key& k) const { return static_cast<size_t>(k.v); }
    size_t operator()(const ExplicitProxy& p) const {
      return static_cast<size_t>(p.v);
    }
  };
  struct OverloadedEq {
    bool operator()(const Key& a, const Key& b) const { return a.v == b.v; }
    bool operator()(const Key& a, const ExplicitProxy& b) const {
      return a.v == b.v;
    }
  };

  absl::flat_hash_set<Key, OverloadedHash, OverloadedEq> set;
  int conversions = 0;
  EXPECT_TRUE(set.emplace(ExplicitProxy{42, &conversions}).second);
  EXPECT_EQ(conversions, 1);
  EXPECT_FALSE(set.emplace(ExplicitProxy{42, &conversions}).second);
  EXPECT_EQ(conversions, 1);
}

TEST(Table, DecomposeRangeInsert) {
  if (SwisstableGenerationsEnabled()) {
    GTEST_SKIP() << "Generations being enabled causes extra rehashes.";
  }

  TestDecomposeRangeInsert<DecomposeHash, DecomposeEq>();
  TestDecomposeRangeInsert<TransparentHashIntOverload, DecomposeEq>();
  TestDecomposeRangeInsert<TransparentHashIntOverload,
                           TransparentEqIntOverload>();
  TestDecomposeRangeInsert<DecomposeHash, TransparentEqIntOverload>();
  TestDecomposeRangeInsert<absl::TransparentHash<DecomposeType, int>,
                           TransparentEqIntOverload>();
}

TEST(Table, DerivedKeyMap) {
  struct DerivedDecomposeType : DecomposeType {
    using DecomposeType::DecomposeType;
  };
  const DerivedDecomposeType d(2);
  absl::flat_hash_map<DecomposeType, int> map;
  std::pair<DerivedDecomposeType, int> p(DerivedDecomposeType(10), 100);
  EXPECT_TRUE(map.insert(p).second);
  EXPECT_TRUE(map.insert({d, 200}).second);
  EXPECT_FALSE(map.try_emplace(d, 300).second);
  EXPECT_EQ(map.find(d)->second, 200);
  EXPECT_EQ(map[d], 200);
}

TEST(Table, DerivedKeyTrivialSet) {
  struct TrivialBase {
    int v;
  };
  struct TrivialDerived : TrivialBase {};
  struct TrivialHash {
    size_t operator()(TrivialBase k) const { return static_cast<size_t>(k.v); }
  };
  struct TrivialEq {
    bool operator()(TrivialBase a, TrivialBase b) const { return a.v == b.v; }
  };
  absl::flat_hash_set<TrivialBase, TrivialHash, TrivialEq> set;
  const TrivialDerived td{{7}};
  EXPECT_TRUE(set.insert(td).second);
  EXPECT_EQ(set.insert(set.begin(), td)->v, 7);
}

struct TemplatedConversionProxy {
  int v;
  template <typename T>
  operator T() const {  // NOLINT(google-explicit-constructor)
    static_assert(std::is_same_v<T, int>);
    return T(v);
  }
};

TEST(Table, InsertTemplatedConversionOperator) {
  absl::flat_hash_set<int> set;
  const TemplatedConversionProxy p{42};
  EXPECT_TRUE(set.insert(p).second);
  EXPECT_EQ(*set.insert(set.begin(), TemplatedConversionProxy{42}), 42);
  EXPECT_THAT(set, ElementsAre(42));
}

struct Modulo1000Hash {
  size_t operator()(int64_t x) const { return static_cast<size_t>(x) % 1000; }
};

struct Modulo1000HashTable
    : public raw_hash_set<IntPolicy, Modulo1000Hash, std::equal_to<int64_t>,
                          std::allocator<int>> {};

// Test that rehash with no resize happen in case of many deleted slots.
TEST(Table, RehashWithNoResize) {
  if (SwisstableGenerationsEnabled()) {
    GTEST_SKIP() << "Generations being enabled causes extra rehashes.";
  }

  Modulo1000HashTable t;
  // Adding the same length (and the same hash) strings
  // to have at least kMinFullGroups groups
  // with Group::kWidth collisions. Then fill up to MaxDensitySize;
  const size_t kMinFullGroups = 7;
  std::vector<int> keys;
  for (size_t i = 0; i < MaxDensitySize(Group::kWidth * kMinFullGroups); ++i) {
    int k = i * 1000;
    t.emplace(k);
    keys.push_back(k);
  }
  const size_t capacity = t.capacity();

  // Remove elements from all groups except the first and the last one.
  // All elements removed from full groups will be marked as ctrl_t::kDeleted.
  const size_t erase_begin = Group::kWidth / 2;
  const size_t erase_end = (t.size() / Group::kWidth - 1) * Group::kWidth;
  for (size_t i = erase_begin; i < erase_end; ++i) {
    EXPECT_EQ(1, t.erase(keys[i])) << i;
  }
  keys.erase(keys.begin() + erase_begin, keys.begin() + erase_end);

  auto last_key = keys.back();
  size_t last_key_num_probes = GetHashtableDebugNumProbes(t, last_key);

  // Make sure that we have to make a lot of probes for last key.
  ASSERT_GT(last_key_num_probes, kMinFullGroups);

  int x = 1;
  // Insert and erase one element, before inplace rehash happen.
  while (last_key_num_probes == GetHashtableDebugNumProbes(t, last_key)) {
    t.emplace(x);
    ASSERT_EQ(capacity, t.capacity());
    // All elements should be there.
    ASSERT_TRUE(t.find(x) != t.end()) << x;
    for (const auto& k : keys) {
      ASSERT_TRUE(t.find(k) != t.end()) << k;
    }
    t.erase(x);
    ++x;
  }
}

// Collect N bad keys by following algorithm:
// 1. Create an empty table and reserve it to 2 * N.
// 2. Insert N random elements.
// 3. Take first Group::kWidth - 1 to bad_keys array.
// 4. Clear the table without resize.
// 5. Go to point 2 while N keys not collected
std::vector<int64_t> CollectBadMergeKeys(size_t N) {
  static constexpr int kGroupSize = Group::kWidth - 1;

  auto topk_range = [](size_t b, size_t e,
                       IntTable* t) -> std::vector<int64_t> {
    for (size_t i = b; i != e; ++i) {
      t->emplace(i);
    }
    std::vector<int64_t> res;
    res.reserve(kGroupSize);
    auto it = t->begin();
    for (size_t i = b; i != e && i != b + kGroupSize; ++i, ++it) {
      res.push_back(*it);
    }
    return res;
  };

  std::vector<int64_t> bad_keys;
  bad_keys.reserve(N);
  IntTable t;
  t.reserve(N * 2);

  for (size_t b = 0; bad_keys.size() < N; b += N) {
    auto keys = topk_range(b, b + N, &t);
    bad_keys.insert(bad_keys.end(), keys.begin(), keys.end());
    t.erase(t.begin(), t.end());
    EXPECT_TRUE(t.empty());
  }
  return bad_keys;
}

struct ProbeStats {
  // Number of elements with specific probe length over all tested tables.
  std::vector<size_t> all_probes_histogram;
  // Ratios total_probe_length/size for every tested table.
  std::vector<double> single_table_ratios;

  // Average ratio total_probe_length/size over tables.
  double AvgRatio() const {
    return std::accumulate(single_table_ratios.begin(),
                           single_table_ratios.end(), 0.0) /
           single_table_ratios.size();
  }

  // Maximum ratio total_probe_length/size over tables.
  double MaxRatio() const {
    return *std::max_element(single_table_ratios.begin(),
                             single_table_ratios.end());
  }

  // Percentile ratio total_probe_length/size over tables.
  double PercentileRatio(double Percentile = 0.95) const {
    auto r = single_table_ratios;
    auto mid = r.begin() + static_cast<size_t>(r.size() * Percentile);
    if (mid != r.end()) {
      std::nth_element(r.begin(), mid, r.end());
      return *mid;
    } else {
      return MaxRatio();
    }
  }

  // Maximum probe length over all elements and all tables.
  size_t MaxProbe() const { return all_probes_histogram.size(); }

  // Fraction of elements with specified probe length.
  std::vector<double> ProbeNormalizedHistogram() const {
    double total_elements = std::accumulate(all_probes_histogram.begin(),
                                            all_probes_histogram.end(), 0ull);
    std::vector<double> res;
    for (size_t p : all_probes_histogram) {
      res.push_back(p / total_elements);
    }
    return res;
  }

  size_t PercentileProbe(double Percentile = 0.99) const {
    size_t idx = 0;
    for (double p : ProbeNormalizedHistogram()) {
      if (Percentile > p) {
        Percentile -= p;
        ++idx;
      } else {
        return idx;
      }
    }
    return idx;
  }

  friend std::ostream& operator<<(std::ostream& out, const ProbeStats& s) {
    out << "{AvgRatio:" << s.AvgRatio() << ", MaxRatio:" << s.MaxRatio()
        << ", PercentileRatio:" << s.PercentileRatio()
        << ", MaxProbe:" << s.MaxProbe() << ", Probes=[";
    for (double p : s.ProbeNormalizedHistogram()) {
      out << p << ",";
    }
    out << "]}";

    return out;
  }
};

struct ExpectedStats {
  double avg_ratio;
  double max_ratio;
  std::vector<std::pair<double, double>> pecentile_ratios;
  std::vector<std::pair<double, double>> pecentile_probes;

  friend std::ostream& operator<<(std::ostream& out, const ExpectedStats& s) {
    out << "{AvgRatio:" << s.avg_ratio << ", MaxRatio:" << s.max_ratio
        << ", PercentileRatios: [";
    for (auto el : s.pecentile_ratios) {
      out << el.first << ":" << el.second << ", ";
    }
    out << "], PercentileProbes: [";
    for (auto el : s.pecentile_probes) {
      out << el.first << ":" << el.second << ", ";
    }
    out << "]}";

    return out;
  }
};

void VerifyStats(size_t size, const ExpectedStats& exp,
                 const ProbeStats& stats) {
  EXPECT_LT(stats.AvgRatio(), exp.avg_ratio) << size << " " << stats;
  EXPECT_LT(stats.MaxRatio(), exp.max_ratio) << size << " " << stats;
  for (auto pr : exp.pecentile_ratios) {
    EXPECT_LE(stats.PercentileRatio(pr.first), pr.second)
        << size << " " << pr.first << " " << stats;
  }

  for (auto pr : exp.pecentile_probes) {
    EXPECT_LE(stats.PercentileProbe(pr.first), pr.second)
        << size << " " << pr.first << " " << stats;
  }
}

using ProbeStatsPerSize = std::map<size_t, ProbeStats>;

// Collect total ProbeStats on num_iters iterations of the following algorithm:
// 1. Create new table and reserve it to keys.size() * 2
// 2. Insert all keys xored with seed
// 3. Collect ProbeStats from final table.
ProbeStats CollectProbeStatsOnKeysXoredWithSeed(
    const std::vector<int64_t>& keys, size_t num_iters) {
  const size_t reserve_size = keys.size() * 2;

  ProbeStats stats;

  int64_t seed = 0x71b1a19b907d6e33;
  while (num_iters--) {
    seed = static_cast<int64_t>(static_cast<uint64_t>(seed) * 17 + 13);
    IntTable t1;
    t1.reserve(reserve_size);
    for (const auto& key : keys) {
      t1.emplace(key ^ seed);
    }

    auto probe_histogram = GetHashtableDebugNumProbesHistogram(t1);
    stats.all_probes_histogram.resize(
        std::max(stats.all_probes_histogram.size(), probe_histogram.size()));
    std::transform(probe_histogram.begin(), probe_histogram.end(),
                   stats.all_probes_histogram.begin(),
                   stats.all_probes_histogram.begin(), std::plus<size_t>());

    size_t total_probe_seq_length = 0;
    for (size_t i = 0; i < probe_histogram.size(); ++i) {
      total_probe_seq_length += i * probe_histogram[i];
    }
    stats.single_table_ratios.push_back(total_probe_seq_length * 1.0 /
                                        keys.size());
    t1.erase(t1.begin(), t1.end());
  }
  return stats;
}

ExpectedStats XorSeedExpectedStats() {
  constexpr bool kRandomizesInserts =
#ifdef NDEBUG
      false;
#else   // NDEBUG
      true;
#endif  // NDEBUG

  // The effective load factor is larger in non-opt mode because we insert
  // elements out of order.
  switch (container_internal::Group::kWidth) {
    case 8:
      if (kRandomizesInserts) {
        return {0.05,
                1.0,
                {{0.95, 0.5}},
                {{0.95, 0}, {0.99, 2}, {0.999, 4}, {0.9999, 10}}};
      } else {
        return {0.05,
                2.0,
                {{0.95, 0.1}},
                {{0.95, 0}, {0.99, 2}, {0.999, 4}, {0.9999, 10}}};
      }
    case 16:
      if (kRandomizesInserts) {
        return {0.1,
                2.0,
                {{0.95, 0.1}},
                {{0.95, 0}, {0.99, 1}, {0.999, 8}, {0.9999, 15}}};
      } else {
        return {0.05,
                1.0,
                {{0.95, 0.05}},
                {{0.95, 0}, {0.99, 1}, {0.999, 4}, {0.9999, 10}}};
      }
  }
  LOG(FATAL) << "Unknown Group width";
  return {};
}

// TODO(b/80415403): Figure out why this test is so flaky, esp. on MSVC
TEST(Table, DISABLED_EnsureNonQuadraticTopNXorSeedByProbeSeqLength) {
  ProbeStatsPerSize stats;
  std::vector<size_t> sizes = {Group::kWidth << 5, Group::kWidth << 10};
  for (size_t size : sizes) {
    stats[size] =
        CollectProbeStatsOnKeysXoredWithSeed(CollectBadMergeKeys(size), 200);
  }
  auto expected = XorSeedExpectedStats();
  for (size_t size : sizes) {
    auto& stat = stats[size];
    VerifyStats(size, expected, stat);
    LOG(INFO) << size << " " << stat;
  }
}

// Collect total ProbeStats on num_iters iterations of the following algorithm:
// 1. Create new table
// 2. Select 10% of keys and insert 10 elements key * 17 + j * 13
// 3. Collect ProbeStats from final table
ProbeStats CollectProbeStatsOnLinearlyTransformedKeys(
    const std::vector<int64_t>& keys, size_t num_iters) {
  ProbeStats stats;

  absl::InsecureBitGen rng;
  auto linear_transform = [](size_t x, size_t y) { return x * 17 + y * 13; };
  std::uniform_int_distribution<size_t> dist(0, keys.size() - 1);
  while (num_iters--) {
    IntTable t1;
    size_t num_keys = keys.size() / 10;
    size_t start = dist(rng);
    for (size_t i = 0; i != num_keys; ++i) {
      for (size_t j = 0; j != 10; ++j) {
        t1.emplace(linear_transform(keys[(i + start) % keys.size()], j));
      }
    }

    auto probe_histogram = GetHashtableDebugNumProbesHistogram(t1);
    stats.all_probes_histogram.resize(
        std::max(stats.all_probes_histogram.size(), probe_histogram.size()));
    std::transform(probe_histogram.begin(), probe_histogram.end(),
                   stats.all_probes_histogram.begin(),
                   stats.all_probes_histogram.begin(), std::plus<size_t>());

    size_t total_probe_seq_length = 0;
    for (size_t i = 0; i < probe_histogram.size(); ++i) {
      total_probe_seq_length += i * probe_histogram[i];
    }
    stats.single_table_ratios.push_back(total_probe_seq_length * 1.0 /
                                        t1.size());
    t1.erase(t1.begin(), t1.end());
  }
  return stats;
}

ExpectedStats LinearTransformExpectedStats() {
  constexpr bool kRandomizesInserts =
#ifdef NDEBUG
      false;
#else   // NDEBUG
      true;
#endif  // NDEBUG

  // The effective load factor is larger in non-opt mode because we insert
  // elements out of order.
  switch (container_internal::Group::kWidth) {
    case 8:
      if (kRandomizesInserts) {
        return {0.1,
                0.5,
                {{0.95, 0.3}},
                {{0.95, 0}, {0.99, 1}, {0.999, 8}, {0.9999, 15}}};
      } else {
        return {0.4,
                0.6,
                {{0.95, 0.5}},
                {{0.95, 1}, {0.99, 14}, {0.999, 23}, {0.9999, 26}}};
      }
    case 16:
      if (kRandomizesInserts) {
        return {0.1,
                0.4,
                {{0.95, 0.3}},
                {{0.95, 1}, {0.99, 2}, {0.999, 9}, {0.9999, 15}}};
      } else {
        return {0.05,
                0.2,
                {{0.95, 0.1}},
                {{0.95, 0}, {0.99, 1}, {0.999, 6}, {0.9999, 10}}};
      }
  }
  LOG(FATAL) << "Unknown Group width";
  return {};
}

// TODO(b/80415403): Figure out why this test is so flaky.
TEST(Table, DISABLED_EnsureNonQuadraticTopNLinearTransformByProbeSeqLength) {
  ProbeStatsPerSize stats;
  std::vector<size_t> sizes = {Group::kWidth << 5, Group::kWidth << 10};
  for (size_t size : sizes) {
    stats[size] = CollectProbeStatsOnLinearlyTransformedKeys(
        CollectBadMergeKeys(size), 300);
  }
  auto expected = LinearTransformExpectedStats();
  for (size_t size : sizes) {
    auto& stat = stats[size];
    VerifyStats(size, expected, stat);
    LOG(INFO) << size << " " << stat;
  }
}

TEST(Table, EraseCollision) {
  BadTable t;

  // 1 2 3
  t.emplace(1);
  t.emplace(2);
  t.emplace(3);
  EXPECT_THAT(*t.find(1), 1);
  EXPECT_THAT(*t.find(2), 2);
  EXPECT_THAT(*t.find(3), 3);
  EXPECT_EQ(3, t.size());

  // 1 DELETED 3
  t.erase(t.find(2));
  EXPECT_THAT(*t.find(1), 1);
  EXPECT_TRUE(t.find(2) == t.end());
  EXPECT_THAT(*t.find(3), 3);
  EXPECT_EQ(2, t.size());

  // DELETED DELETED 3
  t.erase(t.find(1));
  EXPECT_TRUE(t.find(1) == t.end());
  EXPECT_TRUE(t.find(2) == t.end());
  EXPECT_THAT(*t.find(3), 3);
  EXPECT_EQ(1, t.size());

  // DELETED DELETED DELETED
  t.erase(t.find(3));
  EXPECT_TRUE(t.find(1) == t.end());
  EXPECT_TRUE(t.find(2) == t.end());
  EXPECT_TRUE(t.find(3) == t.end());
  EXPECT_EQ(0, t.size());
}

TEST(Table, EraseInsertProbing) {
  BadTable t(100);

  // 1 2 3 4
  t.emplace(1);
  t.emplace(2);
  t.emplace(3);
  t.emplace(4);

  // 1 DELETED 3 DELETED
  t.erase(t.find(2));
  t.erase(t.find(4));

  // 1 10 3 11 12
  t.emplace(10);
  t.emplace(11);
  t.emplace(12);

  EXPECT_EQ(5, t.size());
  EXPECT_THAT(t, UnorderedElementsAre(1, 10, 3, 11, 12));
}

TEST(Table, GrowthInfoDeletedBit) {
  BadTable t;
  int64_t init_count = static_cast<int64_t>(
      CapacityToGrowth(NormalizeCapacity(Group::kWidth + 1)));
  for (int64_t i = 0; i < init_count; ++i) {
    t.insert(i);
  }
  EXPECT_TRUE(RawHashSetTestOnlyAccess::GetCommon(t)
                  .GetGrowthInfoLowerBound()
                  .HasNoDeleted());
  t.erase(0);
  EXPECT_EQ(RawHashSetTestOnlyAccess::CountTombstones(t), 1);
  EXPECT_FALSE(RawHashSetTestOnlyAccess::GetCommon(t)
                   .GetGrowthInfoLowerBound()
                   .HasNoDeleted());
  t.rehash(0);
  EXPECT_EQ(RawHashSetTestOnlyAccess::CountTombstones(t), 0);
  EXPECT_TRUE(RawHashSetTestOnlyAccess::GetCommon(t)
                  .GetGrowthInfoLowerBound()
                  .HasNoDeleted());
}

// Following two tests use non-SOO table because they test for 0 capacity.
TEST(Table, RehashZeroDoesNotAllocateOnEmptyTable) {
  NonSooIntTable t;
  t.rehash(0);
  EXPECT_EQ(0, t.bucket_count());
}

TEST(Table, RehashZeroDeallocatesEmptyTable) {
  NonSooIntTable t;
  t.emplace(0);
  t.clear();
  EXPECT_NE(0, t.bucket_count());
  t.rehash(0);
  EXPECT_EQ(0, t.bucket_count());
}

TEST(Table, ConstructFromInitList) {
  using P = std::pair<std::string, std::string>;
  struct Q {
    operator P() const { return {}; }  // NOLINT
  };
  StringTable t = {P(), Q(), {}, {{}, {}}};
}

TEST(Table, CopyConstructWithAlloc) {
  StringTable t;
  t.emplace("a", "b");
  EXPECT_EQ(1, t.size());
  StringTable u(t, Alloc<std::pair<std::string, std::string>>());
  EXPECT_EQ(1, u.size());
  EXPECT_THAT(*u.find("a"), Pair("a", "b"));
}

struct ExplicitAllocIntTable
    : raw_hash_set<IntPolicy, hash_default_hash<int64_t>,
                   std::equal_to<int64_t>, Alloc<int64_t>> {
  ExplicitAllocIntTable() = default;
};

TEST(Table, AllocWithExplicitCtor) {
  ExplicitAllocIntTable t;
  EXPECT_EQ(0, t.size());
}

TEST(Table, MoveConstruct) {
  {
    StringTable t;
    t.emplace("a", "b");
    EXPECT_EQ(1, t.size());

    StringTable u(std::move(t));
    EXPECT_EQ(1, u.size());
    EXPECT_THAT(*u.find("a"), Pair("a", "b"));
  }
  {
    StringTable t;
    t.emplace("a", "b");
    EXPECT_EQ(1, t.size());

    StringTable u{std::move(t)};
    EXPECT_EQ(1, u.size());
    EXPECT_THAT(*u.find("a"), Pair("a", "b"));
  }
  {
    StringTable t;
    t.emplace("a", "b");
    EXPECT_EQ(1, t.size());

    StringTable u = std::move(t);
    EXPECT_EQ(1, u.size());
    EXPECT_THAT(*u.find("a"), Pair("a", "b"));
  }
}

TEST(Table, MoveConstructWithAlloc) {
  StringTable t;
  t.emplace("a", "b");
  EXPECT_EQ(1, t.size());
  StringTable u(std::move(t), Alloc<std::pair<std::string, std::string>>());
  EXPECT_EQ(1, u.size());
  EXPECT_THAT(*u.find("a"), Pair("a", "b"));
}

TEST(Table, CopyAssign) {
  StringTable t;
  t.emplace("a", "b");
  EXPECT_EQ(1, t.size());
  StringTable u;
  u = t;
  EXPECT_EQ(1, u.size());
  EXPECT_THAT(*u.find("a"), Pair("a", "b"));
}

TEST(Table, CopySelfAssign) {
  StringTable t;
  t.emplace("a", "b");
  EXPECT_EQ(1, t.size());
  t = *&t;
  EXPECT_EQ(1, t.size());
  EXPECT_THAT(*t.find("a"), Pair("a", "b"));
}

TEST(Table, MoveAssign) {
  StringTable t;
  t.emplace("a", "b");
  EXPECT_EQ(1, t.size());
  StringTable u;
  u = std::move(t);
  EXPECT_EQ(1, u.size());
  EXPECT_THAT(*u.find("a"), Pair("a", "b"));
}

TEST(Table, MoveSelfAssign) {
  StringTable t;
  t.emplace("a", "b");
  EXPECT_EQ(1, t.size());
  t = std::move(*&t);
  if (SwisstableGenerationsEnabled()) {
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(t.contains("a"), "self-move-assigned");
  }
  // As long as we don't crash, it's fine.
}

TEST(Table, Equality) {
  StringTable t;
  std::vector<std::pair<std::string, std::string>> v = {{"a", "b"},
                                                        {"aa", "bb"}};
  t.insert(std::begin(v), std::end(v));
  StringTable u = t;
  EXPECT_EQ(u, t);
}

TEST(Table, Equality2) {
  StringTable t;
  std::vector<std::pair<std::string, std::string>> v1 = {{"a", "b"},
                                                         {"aa", "bb"}};
  t.insert(std::begin(v1), std::end(v1));
  StringTable u;
  std::vector<std::pair<std::string, std::string>> v2 = {{"a", "a"},
                                                         {"aa", "aa"}};
  u.insert(std::begin(v2), std::end(v2));
  EXPECT_NE(u, t);
}

TEST(Table, Equality3) {
  StringTable t;
  std::vector<std::pair<std::string, std::string>> v1 = {{"b", "b"},
                                                         {"bb", "bb"}};
  t.insert(std::begin(v1), std::end(v1));
  StringTable u;
  std::vector<std::pair<std::string, std::string>> v2 = {{"a", "a"},
                                                         {"aa", "aa"}};
  u.insert(std::begin(v2), std::end(v2));
  EXPECT_NE(u, t);
}

struct KeyWithCustomContainerEq {
  int id;
  int payload;

  struct Hash {
    using is_transparent = void;
    size_t operator()(const KeyWithCustomContainerEq& k) const {
      return absl::HashOf(k.id);
    }
  };
  struct Eq {
    using is_transparent = void;
    bool operator()(const KeyWithCustomContainerEq& a,
                    const KeyWithCustomContainerEq& b) const {
      return a.id == b.id;
    }
  };
  using absl_container_hash = Hash;
  using absl_container_eq = Eq;

  bool operator==(const KeyWithCustomContainerEq& other) const {
    return id == other.id && payload == other.payload;
  }
};

TEST(Table, EqualityComparesValueWhenUsingAbslContainerEq) {
  absl::flat_hash_set<KeyWithCustomContainerEq> a = {{1, 10}};
  absl::flat_hash_set<KeyWithCustomContainerEq> b = {{1, 20}};
  absl::flat_hash_set<KeyWithCustomContainerEq> c = {{1, 10}};
  EXPECT_NE(a, b);
  EXPECT_EQ(a, c);
}

TEST(Table, NoThrowMoveConstruct) {
  ASSERT_TRUE(
      std::is_nothrow_copy_constructible_v<absl::Hash<absl::string_view>>);
  ASSERT_TRUE(
      std::is_nothrow_copy_constructible_v<std::equal_to<absl::string_view>>);
  ASSERT_TRUE(std::is_nothrow_copy_constructible_v<std::allocator<int>>);
  EXPECT_TRUE(std::is_nothrow_move_constructible_v<StringTable>);
}

TEST(Table, NoThrowMoveAssign) {
  ASSERT_TRUE(std::is_nothrow_move_assignable_v<absl::Hash<absl::string_view>>);
  ASSERT_TRUE(
      std::is_nothrow_move_assignable_v<std::equal_to<absl::string_view>>);
  ASSERT_TRUE(std::is_nothrow_move_assignable_v<std::allocator<int>>);
  ASSERT_TRUE(
      std::allocator_traits<std::allocator<int>>::is_always_equal::value);
  EXPECT_TRUE(std::is_nothrow_move_assignable_v<StringTable>);
}

TEST(Table, NoThrowSwappable) {
  ASSERT_TRUE(std::is_nothrow_swappable<absl::Hash<absl::string_view>>());
  ASSERT_TRUE(std::is_nothrow_swappable<std::equal_to<absl::string_view>>());
  ASSERT_TRUE(std::is_nothrow_swappable<std::allocator<int>>());
  EXPECT_TRUE(std::is_nothrow_swappable<StringTable>());
}

TEST(Table, HeterogeneousLookup) {
  struct Hash {
    size_t operator()(int64_t i) const { return i; }
    size_t operator()(double i) const {
      ADD_FAILURE();
      return i;
    }
  };
  struct Eq {
    bool operator()(int64_t a, int64_t b) const { return a == b; }
    bool operator()(double a, int64_t b) const {
      ADD_FAILURE();
      return a == b;
    }
    bool operator()(int64_t a, double b) const {
      ADD_FAILURE();
      return a == b;
    }
    bool operator()(double a, double b) const {
      ADD_FAILURE();
      return a == b;
    }
  };

  struct THash {
    using is_transparent = void;
    size_t operator()(int64_t i) const { return i; }
    size_t operator()(double i) const { return i; }
  };
  struct TEq {
    using is_transparent = void;
    bool operator()(int64_t a, int64_t b) const { return a == b; }
    bool operator()(double a, int64_t b) const { return a == b; }
    bool operator()(int64_t a, double b) const { return a == b; }
    bool operator()(double a, double b) const { return a == b; }
  };

  raw_hash_set<IntPolicy, Hash, Eq, Alloc<int64_t>> s{0, 1, 2};
  // It will convert to int64_t before the query.
  EXPECT_EQ(1, *s.find(double{1.1}));

  raw_hash_set<IntPolicy, THash, TEq, Alloc<int64_t>> ts{0, 1, 2};
  // It will try to use the double, and fail to find the object.
  EXPECT_TRUE(ts.find(1.1) == ts.end());
}

template <class Table>
using CallFind = decltype(std::declval<Table&>().find(17));

template <class Table>
using CallErase = decltype(std::declval<Table&>().erase(17));

template <class Table>
using CallExtract = decltype(std::declval<Table&>().extract(17));

template <class Table>
using CallPrefetch = decltype(std::declval<Table&>().prefetch(17));

template <class Table>
using CallCount = decltype(std::declval<Table&>().count(17));

template <template <typename> class C, class Table, class = void>
struct VerifyResultOf : std::false_type {};

template <template <typename> class C, class Table>
struct VerifyResultOf<C, Table, std::void_t<C<Table>>> : std::true_type {};

TEST(Table, HeterogeneousLookupOverloads) {
  using NonTransparentTable =
      raw_hash_set<StringPolicy, absl::Hash<absl::string_view>,
                   std::equal_to<absl::string_view>, std::allocator<int>>;

  EXPECT_FALSE((VerifyResultOf<CallFind, NonTransparentTable>()));
  EXPECT_FALSE((VerifyResultOf<CallErase, NonTransparentTable>()));
  EXPECT_FALSE((VerifyResultOf<CallExtract, NonTransparentTable>()));
  EXPECT_FALSE((VerifyResultOf<CallPrefetch, NonTransparentTable>()));
  EXPECT_FALSE((VerifyResultOf<CallCount, NonTransparentTable>()));

  using TransparentTable =
      raw_hash_set<StringPolicy, hash_default_hash<absl::string_view>,
                   hash_default_eq<absl::string_view>, std::allocator<int>>;

  EXPECT_TRUE((VerifyResultOf<CallFind, TransparentTable>()));
  EXPECT_TRUE((VerifyResultOf<CallErase, TransparentTable>()));
  EXPECT_TRUE((VerifyResultOf<CallExtract, TransparentTable>()));
  EXPECT_TRUE((VerifyResultOf<CallPrefetch, TransparentTable>()));
  EXPECT_TRUE((VerifyResultOf<CallCount, TransparentTable>()));
}

TEST(Table, StringViewConversionCount) {
  DisableSampling();

  struct ConvertibleToStringView {
    absl::string_view value;
    mutable int num_conversions = 0;

    operator absl::string_view() const {  // NOLINT(runtime/explicit)
      ++num_conversions;
      return value;
    }
  };

  const auto test_table = [] {
    using Policy = ValuePolicy<absl::string_view, /*kTransferable=*/true>;
    using Table = raw_hash_set<Policy, hash_default_hash<absl::string_view>,
                               hash_default_eq<absl::string_view>>;
    Table t;

    // Empty table: no conversion to string_view.
    {
      ConvertibleToStringView k{"a"};
      EXPECT_EQ(t.find(k), t.end());
      EXPECT_EQ(k.num_conversions, 0);
    }
    {
      ConvertibleToStringView k{"a"};
      t.lazy_emplace(k, [&](const auto& ctor) {
        EXPECT_EQ(k.num_conversions, 0);
        ctor("a");
      });
    }

    // Single-element table: 1 conversion to string_view.
    ASSERT_TRUE(RawHashSetTestOnlyAccess::GetCommon(t).is_small());
    {
      ConvertibleToStringView k{"a"};
      EXPECT_NE(t.find(k), t.end());
      EXPECT_EQ(k.num_conversions, 1);
    }
    {
      ConvertibleToStringView k{"b"};
      EXPECT_EQ(t.find(k), t.end());
      EXPECT_EQ(k.num_conversions, 1);
    }
    {
      ConvertibleToStringView k{"a"};
      EXPECT_FALSE(t.emplace(k).second);
      EXPECT_EQ(k.num_conversions, 1);
    }

    // Many-element table: 1 conversion to string_view.
    t.insert("b");
    t.insert("c");
    ASSERT_FALSE(RawHashSetTestOnlyAccess::GetCommon(t).is_small());
    {
      ConvertibleToStringView k{"a"};
      EXPECT_NE(t.find(k), t.end());
      EXPECT_EQ(k.num_conversions, 1);
    }
    {
      ConvertibleToStringView k{"z"};
      EXPECT_EQ(t.find(k), t.end());
      EXPECT_EQ(k.num_conversions, 1);
    }
    {
      ConvertibleToStringView k{"a"};
      EXPECT_FALSE(t.emplace(k).second);
      EXPECT_EQ(k.num_conversions, 1);
    }
    {
      ConvertibleToStringView k{"d"};
      t.lazy_emplace(k, [&](const auto& ctor) {
        EXPECT_EQ(k.num_conversions, 1);
        ctor("d");
      });
    }
  };

  test_table();
}

TEST(Iterator, IsDefaultConstructible) {
  StringTable::iterator i;
  EXPECT_TRUE(i == StringTable::iterator());
}

TEST(ConstIterator, IsDefaultConstructible) {
  StringTable::const_iterator i;
  EXPECT_TRUE(i == StringTable::const_iterator());
}

TEST(Iterator, ConvertsToConstIterator) {
  StringTable::iterator i;
  EXPECT_TRUE(i == StringTable::const_iterator());
}

TEST(Iterator, Iterates) {
  IntTable t;
  for (size_t i = 3; i != 6; ++i) EXPECT_TRUE(t.emplace(i).second);
  EXPECT_THAT(t, UnorderedElementsAre(3, 4, 5));
}

TEST(Table, Merge) {
  StringTable t1, t2;
  t1.emplace("0", "-0");
  t1.emplace("1", "-1");
  t2.emplace("0", "~0");
  t2.emplace("2", "~2");

  EXPECT_THAT(t1, UnorderedElementsAre(Pair("0", "-0"), Pair("1", "-1")));
  EXPECT_THAT(t2, UnorderedElementsAre(Pair("0", "~0"), Pair("2", "~2")));

  t1.merge(t2);
  EXPECT_THAT(t1, UnorderedElementsAre(Pair("0", "-0"), Pair("1", "-1"),
                                       Pair("2", "~2")));
  EXPECT_THAT(t2, UnorderedElementsAre(Pair("0", "~0")));
}

TEST(Table, MergeSmall) {
  StringTable t1, t2;
  t1.emplace("1", "1");
  t2.emplace("2", "2");

  EXPECT_THAT(t1, UnorderedElementsAre(Pair("1", "1")));
  EXPECT_THAT(t2, UnorderedElementsAre(Pair("2", "2")));

  t2.merge(t1);
  EXPECT_EQ(t1.size(), 0);
  EXPECT_THAT(t2, UnorderedElementsAre(Pair("1", "1"), Pair("2", "2")));
}

TEST(Table, IteratorEmplaceConstructibleRequirement) {
  struct Value {
    explicit Value(absl::string_view view) : value(view) {}
    std::string value;

    bool operator==(const Value& other) const { return value == other.value; }
  };
  struct H {
    size_t operator()(const Value& v) const {
      return absl::Hash<std::string>{}(v.value);
    }
  };

  struct Table
      : InstantiateRawHashSet<ValuePolicy<Value>, H, std::equal_to<Value>,
                              std::allocator<Value>>::type {
    using Base = typename Table::raw_hash_set;
    using Base::Base;
  };

  std::string input[3]{"A", "B", "C"};

  Table t(std::begin(input), std::end(input));
  EXPECT_THAT(t, UnorderedElementsAre(Value{"A"}, Value{"B"}, Value{"C"}));

  input[0] = "D";
  input[1] = "E";
  input[2] = "F";
  t.insert(std::begin(input), std::end(input));
  EXPECT_THAT(t, UnorderedElementsAre(Value{"A"}, Value{"B"}, Value{"C"},
                                      Value{"D"}, Value{"E"}, Value{"F"}));
}

TEST(Nodes, EmptyNodeType) {
  using node_type = StringTable::node_type;
  node_type n;
  EXPECT_FALSE(n);
  EXPECT_TRUE(n.empty());

  EXPECT_TRUE(
      (std::is_same_v<node_type::allocator_type, StringTable::allocator_type>));
}

TEST(Nodes, ExtractInsert) {
  constexpr char k0[] = "Very long string zero.";
  constexpr char k1[] = "Very long string one.";
  constexpr char k2[] = "Very long string two.";
  StringTable t = {{k0, ""}, {k1, ""}, {k2, ""}};
  EXPECT_THAT(t,
              UnorderedElementsAre(Pair(k0, ""), Pair(k1, ""), Pair(k2, "")));

  auto node = t.extract(k0);
  EXPECT_THAT(t, UnorderedElementsAre(Pair(k1, ""), Pair(k2, "")));
  EXPECT_TRUE(node);
  EXPECT_FALSE(node.empty());

  StringTable t2;
  StringTable::insert_return_type res = t2.insert(std::move(node));
  EXPECT_TRUE(res.inserted);
  EXPECT_THAT(*res.position, Pair(k0, ""));
  EXPECT_FALSE(res.node);
  EXPECT_THAT(t2, UnorderedElementsAre(Pair(k0, "")));

  // Not there.
  EXPECT_THAT(t, UnorderedElementsAre(Pair(k1, ""), Pair(k2, "")));
  node = t.extract("Not there!");
  EXPECT_THAT(t, UnorderedElementsAre(Pair(k1, ""), Pair(k2, "")));
  EXPECT_FALSE(node);

  // Inserting nothing.
  res = t2.insert(std::move(node));
  EXPECT_FALSE(res.inserted);
  EXPECT_EQ(res.position, t2.end());
  EXPECT_FALSE(res.node);
  EXPECT_THAT(t2, UnorderedElementsAre(Pair(k0, "")));

  t.emplace(k0, "1");
  node = t.extract(k0);

  // Insert duplicate.
  res = t2.insert(std::move(node));
  EXPECT_FALSE(res.inserted);
  EXPECT_THAT(*res.position, Pair(k0, ""));
  EXPECT_TRUE(res.node);
  EXPECT_FALSE(node);  // NOLINT(bugprone-use-after-move)
}

TEST(Nodes, ExtractInsertSmall) {
  constexpr char k0[] = "Very long string zero.";
  StringTable t = {{k0, ""}};
  EXPECT_THAT(t, UnorderedElementsAre(Pair(k0, "")));

  auto node = t.extract(k0);
  EXPECT_EQ(t.size(), 0);
  EXPECT_TRUE(node);
  EXPECT_FALSE(node.empty());

  StringTable t2;
  StringTable::insert_return_type res = t2.insert(std::move(node));
  EXPECT_TRUE(res.inserted);
  EXPECT_THAT(*res.position, Pair(k0, ""));
  EXPECT_FALSE(res.node);
  EXPECT_THAT(t2, UnorderedElementsAre(Pair(k0, "")));
}

TEST(TableDeathTest, InvalidIteratorAsserts) {
  if (!IsAssertEnabled() && !SwisstableGenerationsEnabled())
    GTEST_SKIP() << "Assertions not enabled.";

  NonSooIntTable t;
  // Extra simple "regexp" as regexp support is highly varied across platforms.
  EXPECT_DEATH_IF_SUPPORTED(++t.end(), "operator.* called on end.. iterator.");
  typename NonSooIntTable::iterator iter;
  EXPECT_DEATH_IF_SUPPORTED(
      ++iter, "operator.* called on default-constructed iterator.");
  t.insert(0);
  t.insert(1);
  iter = t.begin();
  t.erase(iter);
  const char* const kErasedDeathMessage =
      SwisstableGenerationsEnabled()
          ? "operator.* called on invalid iterator.*was likely erased"
          : "operator.* called on invalid iterator.*might have been "
            "erased.*config=asan";
  EXPECT_DEATH_IF_SUPPORTED(++iter, kErasedDeathMessage);
}

TEST(TableDeathTest, InvalidIteratorAssertsSoo) {
  if (!IsAssertEnabled() && !SwisstableGenerationsEnabled())
    GTEST_SKIP() << "Assertions not enabled.";

  SooIntTable t;
  // Extra simple "regexp" as regexp support is highly varied across platforms.
  EXPECT_DEATH_IF_SUPPORTED(t.erase(t.end()),
                            "erase.* called on end.. iterator.");
  typename SooIntTable::iterator iter;
  EXPECT_DEATH_IF_SUPPORTED(
      ++iter, "operator.* called on default-constructed iterator.");

  // We can't detect the erased iterator case as invalid in SOO mode because
  // the control is static constant.
}

#if defined(ABSL_INTERNAL_HASHTABLEZ_SAMPLE)
template <typename T>
class RawHashSamplerTest : public testing::Test {};

using RawHashSamplerTestTypes = ::testing::Types<
    // 32 bits to make sure that table is Soo for 32 bits platform as well.
    // 64 bits table is not SOO due to alignment.
    SooInt32Table, NonSooIntTable>;
TYPED_TEST_SUITE(RawHashSamplerTest, RawHashSamplerTestTypes);

TYPED_TEST(RawHashSamplerTest, Sample) {
  constexpr bool soo_enabled = std::is_same_v<SooInt32Table, TypeParam>;
  // Enable the feature even if the prod default is off.
  SetSamplingRateTo1Percent();

  ASSERT_EQ(TypeParam().capacity(), soo_enabled ? SooCapacity() : 0);

  auto& sampler = GlobalHashtablezSampler();
  size_t start_size = 0;

  // Reserve these utility tables, so that if they sampled, they'll be
  // preexisting.
  absl::flat_hash_set<const HashtablezInfo*> preexisting_info(10);
  absl::flat_hash_map<size_t, int> observed_checksums(10);
  absl::flat_hash_map<ssize_t, int> reservations(10);

  start_size += sampler.Iterate([&](const HashtablezInfo& info) {
    preexisting_info.insert(&info);
    ++start_size;
  });

  std::vector<TypeParam> tables;
  for (int i = 0; i < 1000000; ++i) {
    tables.emplace_back();

    const bool do_reserve = (i % 10 > 5);
    const bool do_rehash = !do_reserve && (i % 10 > 0);

    if (do_reserve) {
      // Don't reserve on all tables.
      tables.back().reserve(10 * (i % 10));
    }

    tables.back().insert(1);
    tables.back().insert(i % 5);

    if (do_rehash) {
      // Rehash some other tables.
      tables.back().rehash(10 * (i % 10));
    }
  }
  size_t end_size = 0;
  end_size += sampler.Iterate([&](const HashtablezInfo& info) {
    ++end_size;
    if (preexisting_info.contains(&info)) return;
    reservations[info.max_reserve.load(std::memory_order_relaxed)]++;
    EXPECT_EQ(info.inline_element_size, sizeof(typename TypeParam::value_type));
    EXPECT_EQ(info.key_size, sizeof(typename TypeParam::key_type));
    EXPECT_EQ(info.value_size, sizeof(typename TypeParam::value_type));

    if (soo_enabled) {
      EXPECT_EQ(info.soo_capacity, SooCapacity());
    } else {
      EXPECT_EQ(info.soo_capacity, 0);
    }
  });

  // Expect that we sampled at the requested sampling rate of ~1%.
  EXPECT_NEAR((end_size - start_size) / static_cast<double>(tables.size()),
              0.01, 0.005);

  ASSERT_EQ(reservations.size(), 10);
  for (const auto& [reservation, count] : reservations) {
    EXPECT_GE(reservation, 0);
    EXPECT_LT(reservation, 100);

    EXPECT_NEAR((100 * count) / static_cast<double>(tables.size()), 0.1, 0.05)
        << reservation;
  }
}

template <typename IntTableType>
std::vector<const HashtablezInfo*> SampleTableMutation(
    absl::FunctionRef<void(IntTableType&)> mutate_table) {
  // Enable the feature even if the prod default is off.
  SetSamplingRateTo1Percent();

  auto& sampler = GlobalHashtablezSampler();
  int64_t start_size = 0;
  // Reserve the table, so that if it sampled, it'll be preexisting.
  absl::flat_hash_set<const HashtablezInfo*> preexisting_info(10);
  start_size += sampler.Iterate([&](const HashtablezInfo& info) {
    preexisting_info.insert(&info);
    ++start_size;
  });

  std::vector<IntTableType> tables;
  for (int i = 0; i < 1000000; ++i) {
    tables.emplace_back();
    mutate_table(tables.back());
  }
  int64_t end_size = 0;
  std::vector<const HashtablezInfo*> infos;
  end_size += sampler.Iterate([&](const HashtablezInfo& info) {
    ++end_size;
    if (preexisting_info.contains(&info)) return;
    infos.push_back(&info);
  });

  // Expect that we sampled at the requested sampling rate of ~1%.
  EXPECT_NEAR((end_size - start_size) / static_cast<double>(tables.size()),
              0.01, 0.005);
  return infos;
}

std::vector<const HashtablezInfo*> SampleSooMutation(
    absl::FunctionRef<void(SooInt32Table&)> mutate_table) {
  return SampleTableMutation<SooInt32Table>(mutate_table);
}

std::vector<const HashtablezInfo*> SampleNonSooMutation(
    absl::FunctionRef<void(NonSooIntTable&)> mutate_table) {
  return SampleTableMutation<NonSooIntTable>(mutate_table);
}

TEST(RawHashSamplerTest, SooTableInsertToEmpty) {
  if (SooInt32Table().capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }
  std::vector<const HashtablezInfo*> infos =
      SampleSooMutation([](SooInt32Table& t) { t.insert(1); });

  for (const HashtablezInfo* info : infos) {
    ASSERT_EQ(info->inline_element_size,
              sizeof(typename SooInt32Table::value_type));
    ASSERT_EQ(info->soo_capacity, SooCapacity());
    ASSERT_EQ(info->capacity, SooCapacity());
    ASSERT_EQ(info->size, 1);
    ASSERT_EQ(info->max_reserve, 0);
    ASSERT_EQ(info->num_erases, 0);
    ASSERT_EQ(info->num_rehashes, 0);
    ASSERT_EQ(info->max_probe_length, 0);
    ASSERT_EQ(info->total_probe_length, 0);
  }
}

TEST(RawHashSamplerTest, NonSooTableInsertToEmpty) {
  std::vector<const HashtablezInfo*> infos =
      SampleNonSooMutation([](NonSooIntTable& t) { t.insert(1); });

  for (const HashtablezInfo* info : infos) {
    ASSERT_EQ(info->inline_element_size,
              sizeof(typename NonSooIntTable::value_type));
    ASSERT_EQ(info->soo_capacity, 0);
    ASSERT_EQ(info->capacity, 1);
    ASSERT_EQ(info->size, 1);
    ASSERT_EQ(info->max_reserve, 0);
    ASSERT_EQ(info->num_erases, 0);
    ASSERT_EQ(info->max_probe_length, 0);
    ASSERT_EQ(info->total_probe_length, 0);
  }
}

// Verifies that repeated insertions and erasures on an SOO table do not cause
// the sampling decision to be evaluated multiple times, preventing
// oversampling.
TEST(RawHashSamplerTest, SooTableRepeatedInsertEraseDoesNotOversample) {
  if (SooInt32Table().capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }
  std::vector<const HashtablezInfo*> infos =
      SampleSooMutation([](SooInt32Table& t) {
        for ([[maybe_unused]] int i = 0; i < 10; ++i) {
          t.insert(1);
          t.erase(1);
        }
      });
  for (const HashtablezInfo* info : infos) {
    EXPECT_EQ(info->soo_capacity, SooCapacity());
    ASSERT_EQ(info->capacity, SooCapacity());
    ASSERT_EQ(info->size, 0);
  }

  // SampleSooMutation checks EXPECT_NEAR(sampled/total, 1%, 0.5%).
  // If the sampling logic is incorrectly evaluated on every 0->1 element
  // transition, the chance of being sampled per table approaches 10% (1 -
  // 0.99^10), which is enough to cause this test to fail. By passing, this test
  // verifies that the sampling decision is evaluated exactly once per SOO table
  // instance.
}

TEST(RawHashSamplerTest, NonSooTableRepeatedInsertEraseCountSizeRight) {
  ASSERT_EQ(NonSooIntTable().capacity(), 0);
  std::vector<const HashtablezInfo*> infos =
      SampleNonSooMutation([](NonSooIntTable& t) {
        for (int i = 0; i < 10; ++i) {
          t.insert(1);
          t.erase(1);
        }
      });
  for (const HashtablezInfo* info : infos) {
    EXPECT_EQ(info->soo_capacity, 0);
    ASSERT_EQ(info->capacity, 1);
    ASSERT_EQ(info->size, 0);
  }
}

TEST(RawHashSamplerTest, NonSooTableRepeatedInsertClearCountSizeRight) {
  ASSERT_EQ(NonSooIntTable().capacity(), 0);
  std::vector<const HashtablezInfo*> infos =
      SampleNonSooMutation([](NonSooIntTable& t) {
        for (int i = 0; i < 10; ++i) {
          t.insert(1);
          t.clear();
        }
      });
  for (const HashtablezInfo* info : infos) {
    EXPECT_EQ(info->soo_capacity, 0);
    ASSERT_EQ(info->capacity, 1);
    ASSERT_EQ(info->size, 0);
  }
}

// Verifies that copy-constructing or copy-assigning an SOO table does not
// incorrectly trigger new sampling evaluations.
TEST(RawHashSamplerTest, SooTableCopyDoesNotOversample) {
  if (SooInt32Table().capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }
  [[maybe_unused]] std::vector<const HashtablezInfo*> infos =
      SampleSooMutation([](SooInt32Table& t) {
        t.insert(1);
        t.erase(1);
        SooInt32Table t_copy(t);
        for (int i = 0; i < 10; ++i) {
          t_copy.insert(1);
          t_copy.erase(1);
        }
        t = std::move(t_copy);
      });
}

// Verifies that move-constructing or move-assigning an SOO table correctly
// transfers the sampling state and does not trigger oversampling.
TEST(RawHashSamplerTest, SooTableMoveDoesNotOversample) {
  if (SooInt32Table().capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }
  [[maybe_unused]] std::vector<const HashtablezInfo*> infos =
      SampleSooMutation([](SooInt32Table& t) {
        t.insert(1);
        t.erase(1);
        SooInt32Table t_moved(std::move(t));
        for (int i = 0; i < 10; ++i) {
          t_moved.insert(1);
          t_moved.erase(1);
        }
        t = std::move(t_moved);
      });
}

TEST(RawHashSamplerTest, SooTableReserveToEmpty) {
  if (SooInt32Table().capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }
  std::vector<const HashtablezInfo*> infos =
      SampleSooMutation([](SooInt32Table& t) { t.reserve(100); });

  for (const HashtablezInfo* info : infos) {
    ASSERT_EQ(info->inline_element_size,
              sizeof(typename SooInt32Table::value_type));
    ASSERT_EQ(info->soo_capacity, SooCapacity());
    ASSERT_GE(info->capacity, ReservedSizeToCapacity(100));
    ASSERT_EQ(info->size, 0);
    ASSERT_EQ(info->max_reserve, 100);
    ASSERT_EQ(info->num_erases, 0);
    ASSERT_EQ(info->max_probe_length, 0);
    ASSERT_EQ(info->total_probe_length, 0);
  }
}

// This tests that reserve on a full SOO table doesn't incorrectly result in new
// (over-)sampling.
TEST(RawHashSamplerTest, SooTableReserveToFullSoo) {
  if (SooInt32Table().capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }
  std::vector<const HashtablezInfo*> infos =
      SampleSooMutation([](SooInt32Table& t) {
        t.insert(1);
        t.reserve(100);
      });

  for (const HashtablezInfo* info : infos) {
    ASSERT_EQ(info->inline_element_size,
              sizeof(typename SooInt32Table::value_type));
    ASSERT_EQ(info->soo_capacity, SooCapacity());
    ASSERT_GE(info->capacity, 100);
    ASSERT_EQ(info->size, 1);
    ASSERT_EQ(info->max_reserve, 100);
    ASSERT_EQ(info->num_erases, 0);
    ASSERT_EQ(info->max_probe_length, 0);
    ASSERT_EQ(info->total_probe_length, 0);
  }
}

TEST(RawHashSamplerTest, SooTableSampleOnCopy) {
  if (SooInt32Table().capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }

  SooInt32Table t_orig;
  t_orig.insert(1);

  std::vector<const HashtablezInfo*> infos =
      SampleSooMutation([&t_orig](SooInt32Table& t) { t = t_orig; });

  for (const HashtablezInfo* info : infos) {
    ASSERT_EQ(info->inline_element_size,
              sizeof(typename SooInt32Table::value_type));
    ASSERT_EQ(info->soo_capacity, SooCapacity());
    ASSERT_EQ(info->capacity, SooCapacity());
    ASSERT_EQ(info->size, 1);
    ASSERT_EQ(info->num_rehashes, 0);
  }
}

TEST(RawHashSamplerTest, NonSooTableSampleOnCopy) {
  NonSooIntTable t_orig;
  t_orig.insert(1);

  std::vector<const HashtablezInfo*> infos =
      SampleNonSooMutation([&t_orig](NonSooIntTable& t) { t = t_orig; });

  for (const HashtablezInfo* info : infos) {
    ASSERT_EQ(info->inline_element_size,
              sizeof(typename NonSooIntTable::value_type));
    ASSERT_EQ(info->soo_capacity, 0);
    ASSERT_EQ(info->capacity, 1);
    ASSERT_EQ(info->size, 1);
  }
}

// This tests that rehash(0) on a sampled table with size that fits in SOO
// doesn't incorrectly result in losing sampling.
TEST(RawHashSamplerTest, SooTableRehashShrinkWhenSizeFitsInSoo) {
  if (SooInt32Table().capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }
  std::vector<const HashtablezInfo*> infos =
      SampleSooMutation([](SooInt32Table& t) {
        t.reserve(100);
        t.insert(1);
        EXPECT_GE(t.capacity(), 100);
        t.rehash(0);
      });

  for (const HashtablezInfo* info : infos) {
    ASSERT_EQ(info->inline_element_size,
              sizeof(typename SooInt32Table::value_type));
    ASSERT_EQ(info->soo_capacity, SooCapacity());
    ASSERT_EQ(info->capacity, NextCapacity(SooCapacity()));
    ASSERT_EQ(info->size, 1);
    ASSERT_EQ(info->max_reserve, 100);
    ASSERT_EQ(info->num_erases, 0);
    ASSERT_EQ(info->max_probe_length, 0);
    ASSERT_EQ(info->total_probe_length, 0);
  }
}

// Verifies that a moved-from table does not retain the sampled state of the
// original table, allowing it to be used without incorrectly updating global
// sampling stats.
TEST(RawHashSamplerTest, MovedFromTableIsNotSampled) {
  if (SooInt32Table().capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }

  SetSamplingRateTo1Percent();
  auto& sampler = GlobalHashtablezSampler();
  size_t start_size = 0;
  absl::flat_hash_set<const HashtablezInfo*> preexisting_info;
  sampler.Iterate([&](const HashtablezInfo& info) {
    preexisting_info.insert(&info);
    ++start_size;
  });

  SooInt32Table t1;
  // Loop until t1 is sampled
  while (true) {
    t1 = SooInt32Table();
    t1.insert(1);
    size_t new_size = 0;
    sampler.Iterate([&](const HashtablezInfo&) { ++new_size; });
    if (new_size > start_size) break;
  }

  // Move the table
  SooInt32Table t2 = std::move(t1);

  // Disable sampling to ensure any new sampling is a bug.
  SetHashtablezEnabled(false);

  // t2 is now the sampled table. t1 is moved-from.
  // We want to verify that t2 is still sampled, and that t1 isn't sampled
  // anymore, even if we insert a new entry into it.
  t1.clear();  // Must clear before using a moved-from table.
  t1.insert(2);
  t2.insert(2);

  // Verify no new sample was generated, and t2's sample size is now 2.
  size_t final_size = 0;
  const HashtablezInfo* latest_info = nullptr;
  size_t dropped = sampler.Iterate([&](const HashtablezInfo& info) {
    ++final_size;
    if (!preexisting_info.contains(&info)) {
      latest_info = &info;
    }
  });
  EXPECT_EQ(0, dropped);
  EXPECT_EQ(final_size, start_size + 1);
  ASSERT_NE(latest_info, nullptr);
  EXPECT_EQ(latest_info->size.load(std::memory_order_relaxed), 2);
  EXPECT_EQ(latest_info->capacity.load(std::memory_order_relaxed),
            NextCapacity(SooCapacity()));
}

struct SampleEveryTable {
  SampleEveryTable() {
    SetHashtablezEnabled(true);
    SetHashtablezSampleParameter(1);
    TestOnlyRefreshSamplingStateForCurrentThread();
  }
  ~SampleEveryTable() { DisableSampling(); }
};

class RawHashSooSamplerTest : public testing::Test {
 protected:
  void SetUp() override {
    if (SooInt32Table().capacity() != SooCapacity()) {
      CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
      GTEST_SKIP() << "not SOO on this platform";
    }
  }

  SampleEveryTable sample_all_;
};

TEST_F(RawHashSooSamplerTest, StaysSooCapacityWithoutGrowthOrReserve) {
  SooInt32Table t;
  t.insert(1);
  const HashtablezInfo* info = HashtablezInfoHandlePeer::GetInfo(t);
  ASSERT_NE(info, nullptr);
  EXPECT_EQ(info->capacity, SooCapacity());

  auto expect_stays_soo = [&](auto op) {
    op();
    EXPECT_EQ(info->capacity, SooCapacity());
  };

  // These operations don't change reported capacity to non-SOO.
  expect_stays_soo([&] { t.erase(t.begin(), t.end()); });
  EXPECT_EQ(info->size, 0);
  expect_stays_soo([&] { t.insert(2); });
  expect_stays_soo([&] { t.rehash(0); });
  expect_stays_soo([&] { t.rehash(1); });
  expect_stays_soo([&] { t.reserve(1); });
  std::optional<SooInt32Table> moved;
  expect_stays_soo([&] { moved.emplace(std::move(t)); });
  EXPECT_EQ(info->size, 1);
  EXPECT_EQ(info->max_reserve, 0);
  EXPECT_EQ(info->num_rehashes, 0);
}

TEST_F(RawHashSooSamplerTest, LeavesSooCapacityOnGrowth) {
  SooInt32Table t;
  t.insert(1);
  const HashtablezInfo* info = HashtablezInfoHandlePeer::GetInfo(t);
  ASSERT_NE(info, nullptr);
  EXPECT_EQ(info->capacity, SooCapacity());

  // Growing to 2 elements transitions reported capacity to 3, and subsequent
  // erases or rehash(0) keep capacity 3 because the table was resized.
  t.insert(2);
  EXPECT_EQ(info->capacity, NextCapacity(SooCapacity()));
  EXPECT_EQ(info->size, 2);
  EXPECT_EQ(info->num_rehashes, 1);

  t.erase(2);
  t.rehash(0);
  EXPECT_EQ(info->capacity, NextCapacity(SooCapacity()));
  EXPECT_EQ(info->size, 1);

  t.erase(t.begin(), t.end());
  EXPECT_EQ(info->capacity, NextCapacity(SooCapacity()));
  EXPECT_EQ(info->size, 0);
}

TEST_F(RawHashSooSamplerTest, LeavesSooCapacityOnReserveOrRehash) {
  // Reserving or rehashing for >1 capacity on a size-1 sampled SOO table
  // transitions reported capacity out of SOO even when heap capacity is 3.
  for (bool use_rehash : {false, true}) {
    SooInt32Table s;
    s.insert(1);
    use_rehash ? s.rehash(2) : s.reserve(2);
    const HashtablezInfo* s_info = HashtablezInfoHandlePeer::GetInfo(s);
    ASSERT_NE(s_info, nullptr);
    EXPECT_EQ(s_info->capacity, NextCapacity(SooCapacity()));
    EXPECT_EQ(s_info->max_reserve, 2);
    EXPECT_EQ(s_info->num_rehashes, 1);
  }

  SooInt32Table reserved_three;
  reserved_three.reserve(3);
  const HashtablezInfo* r3_info =
      HashtablezInfoHandlePeer::GetInfo(reserved_three);
  ASSERT_NE(r3_info, nullptr);
  EXPECT_EQ(r3_info->capacity, NextCapacity(SooCapacity()));
  EXPECT_EQ(r3_info->max_reserve, 3);
  EXPECT_EQ(r3_info->num_rehashes, 1);
}

TYPED_TEST(RawHashSamplerTest, ReportsCapacityMinusBlockedElements) {
  SampleEveryTable sample_all;

  TypeParam t;
  t.reserve(2);
  const HashtablezInfo* info = HashtablezInfoHandlePeer::GetInfo(t);
  ASSERT_NE(info, nullptr);
  // SizeToCapacity(2) == 3 with 1 blocked element, so allocated slots == 2.
  EXPECT_EQ(info->capacity, 2);

  t.insert({1, 2});
  EXPECT_EQ(info->capacity, 2);
  EXPECT_EQ(info->size, 2);

  t.erase(t.begin(), t.end());
  EXPECT_EQ(info->capacity, 2);
  EXPECT_EQ(info->size, 0);

  // Growing past reserved size clears blocked elements.
  t.insert({1, 2, 3});
  EXPECT_EQ(info->capacity, 7);
  EXPECT_EQ(info->size, 3);

  // Copy-constructing a 2-element table reserves exact size 2 (3 - 1 blocked).
  TypeParam src = {10, 20};
  TypeParam copy(src);
  const HashtablezInfo* copy_info = HashtablezInfoHandlePeer::GetInfo(copy);
  ASSERT_NE(copy_info, nullptr);
  EXPECT_EQ(copy_info->capacity, 2);
  EXPECT_EQ(copy_info->size, 2);
}

TEST(RawHashSamplerTest, GtlReclaimExcessCapacityRecordsCompaction) {
  std::vector<const HashtablezInfo*> infos =
      SampleNonSooMutation([](NonSooIntTable& t) {
        t.reserve(64);
        t.insert(1);
        const size_t old_cap = t.capacity();
        GtlReclaimExcessCapacity(t);
        EXPECT_LT(t.capacity(), old_cap);
      });

  for (const HashtablezInfo* info : infos) {
    EXPECT_EQ(info->capacity.load(std::memory_order_relaxed),
              NextCapacity(SizeToCapacity(1)));
    EXPECT_EQ(info->num_compactions.load(std::memory_order_relaxed), 1);
    EXPECT_GT(info->bytes_reclaimed.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(info->max_reserve.load(std::memory_order_relaxed), 64);
  }
}

#endif  // ABSL_INTERNAL_HASHTABLEZ_SAMPLE

TEST(RawHashSamplerTest, DoNotSampleCustomAllocators) {
  // Enable the feature even if the prod default is off.
  SetSamplingRateTo1Percent();

  auto& sampler = GlobalHashtablezSampler();
  int64_t start_size = 0;
  start_size += sampler.Iterate([&](const HashtablezInfo&) { ++start_size; });

  std::vector<CustomAllocIntTable> tables;
  for (int i = 0; i < 100000; ++i) {
    tables.emplace_back();
    tables.back().insert(1);
    tables.push_back(tables.back());  // Copies the table.
  }
  int64_t end_size = 0;
  end_size += sampler.Iterate([&](const HashtablezInfo&) { ++end_size; });

  EXPECT_NEAR((end_size - start_size) / static_cast<double>(tables.size()),
              0.00, 0.001);
}

#ifdef ABSL_HAVE_ADDRESS_SANITIZER
template <class TableType>
class SanitizerTest : public testing::Test {};

using SanitizerTableTypes = ::testing::Types<IntTable, TransferableIntTable>;
TYPED_TEST_SUITE(SanitizerTest, SanitizerTableTypes);

TYPED_TEST(SanitizerTest, PoisoningUnused) {
  TypeParam t;
  for (size_t reserve_size = 2; reserve_size < 1024;
       reserve_size = reserve_size * 3 / 2) {
    t.reserve(reserve_size);
    // Insert something to force an allocation.
    int64_t& v = *t.insert(0).first;

    // Make sure there is something to test.
    ASSERT_GT(t.capacity(), 1);

    int64_t* slots = RawHashSetTestOnlyAccess::GetSlots(t);
    for (size_t i = 0; i < t.capacity(); ++i) {
      EXPECT_EQ(slots + i != &v, __asan_address_is_poisoned(slots + i)) << i;
    }
  }
}

TYPED_TEST(SanitizerTest, PoisoningUnusedOnGrowth) {
  TypeParam t;
  for (int64_t i = 0; i < 100; ++i) {
    t.insert(i);

    int64_t* slots = RawHashSetTestOnlyAccess::GetSlots(t);
    int poisoned = 0;
    for (size_t i = 0; i < t.capacity(); ++i) {
      poisoned += static_cast<int>(__asan_address_is_poisoned(slots + i));
    }
    ASSERT_EQ(poisoned, t.capacity() - t.size());
  }
}

// TODO(b/289225379): poison inline space when empty SOO.
TEST(Sanitizer, PoisoningOnErase) {
  NonSooIntTable t;
  auto& v = *t.insert(0).first;

  EXPECT_FALSE(__asan_address_is_poisoned(&v));
  t.erase(0);
  EXPECT_TRUE(__asan_address_is_poisoned(&v));
}

TEST(Sanitizer, PoisoningOnClear) {
  NonSooIntTable t;
  auto& v = *t.insert(0).first;
  ASSERT_EQ(t.capacity(), 1);

  EXPECT_FALSE(__asan_address_is_poisoned(&v));
  t.clear();
  ASSERT_EQ(t.capacity(), 1);
  EXPECT_TRUE(__asan_address_is_poisoned(&v));
}
#endif  // ABSL_HAVE_ADDRESS_SANITIZER

template <typename T>
class AlignOneTest : public ::testing::Test {};
using AlignOneTestTypes =
    ::testing::Types<Uint8Table, MinimumAlignmentUint8Table>;
TYPED_TEST_SUITE(AlignOneTest, AlignOneTestTypes);

TYPED_TEST(AlignOneTest, AlignOne) {
  // We previously had a bug in which we were copying a control byte over the
  // first slot when alignof(value_type) is 1. We test repeated
  // insertions/erases and verify that the behavior is correct.
  TypeParam t;
  std::bitset<256> verifier;

  // Do repeated insertions/erases from the table.
  for (int64_t i = 0; i < 10000; ++i) {
    SCOPED_TRACE(i);
    const uint8_t u = (i * -i) & 0xFF;
    auto it = t.find(u);
    if (it == t.end()) {
      ASSERT_FALSE(verifier.test(u));
      t.insert(u);
      verifier.set(u);
    } else {
      ASSERT_TRUE(verifier.test(u));
      t.erase(it);
      verifier.reset(u);
    }
  }

  EXPECT_EQ(t.size(), verifier.count());
  for (uint8_t u : t) {
    ASSERT_TRUE(verifier.test(u));
  }
}

TEST(Iterator, InvalidUseCrashesWithSanitizers) {
  if (!SwisstableGenerationsEnabled()) GTEST_SKIP() << "Generations disabled.";

  NonSooIntTable t;
  // Start with 1 element so that `it` is never an end iterator.
  t.insert(-1);
  for (int i = 0; i < 10; ++i) {
    auto it = t.begin();
    t.insert(i);
    EXPECT_DEATH_IF_SUPPORTED(*it, InvalidIteratorMatcher());
    EXPECT_DEATH_IF_SUPPORTED(void(it == t.begin()), InvalidIteratorMatcher());
  }
}

TEST(Iterator, InvalidUseAfterClearSmallNonSooCrashesWithSanitizers) {
  if (!SwisstableGenerationsEnabled()) GTEST_SKIP() << "Generations disabled.";

  NonSooIntTable t;
  t.insert(1);
  ASSERT_EQ(t.capacity(), 1);
  auto it = t.begin();
  t.clear();
  EXPECT_DEATH_IF_SUPPORTED(*it, InvalidIteratorMatcher());
  EXPECT_DEATH_IF_SUPPORTED(void(it == t.begin()), InvalidIteratorMatcher());
}

TEST(Iterator, InvalidUseAfterEraseAndInsertSmallNonSooCrashesWithSanitizers) {
  if (!SwisstableGenerationsEnabled()) GTEST_SKIP() << "Generations disabled.";

  NonSooIntTable t;
  t.insert(1);
  ASSERT_EQ(t.capacity(), 1);
  auto it = t.begin();
  t.erase(it);
  t.insert(2);
  ASSERT_EQ(t.capacity(), 1);
  EXPECT_DEATH_IF_SUPPORTED(*it, InvalidIteratorMatcher());
  EXPECT_DEATH_IF_SUPPORTED(void(it == t.begin()), InvalidIteratorMatcher());

  // Verify that reserved 1-element insertion and post-increment erase keep
  // end() valid.
  NonSooIntTable reserved;
  reserved.reserve(1);
  auto end_it = reserved.end();
  reserved.insert(10);
  EXPECT_NE(reserved.begin(), end_it);
  for (auto cur = reserved.begin(); cur != end_it;) {
    reserved.erase(cur++);
  }
  EXPECT_EQ(reserved.begin(), end_it);
}

TEST(Iterator, InvalidUseWithReserveCrashesWithSanitizers) {
  if (!SwisstableGenerationsEnabled()) GTEST_SKIP() << "Generations disabled.";

  IntTable t;
  t.reserve(10);
  t.insert(0);
  auto it = t.begin();
  // Reserved growth can't rehash.
  for (int i = 1; i < 10; ++i) {
    t.insert(i);
    EXPECT_EQ(*it, 0);
  }
  // ptr will become invalidated on rehash.
  const int64_t* ptr = &*it;
  (void)ptr;

  // erase decreases size but does not decrease reserved growth so the next
  // insertion still invalidates iterators.
  t.erase(0);
  // The first insert after reserved growth is 0 is guaranteed to rehash when
  // generations are enabled.
  t.insert(10);
  EXPECT_DEATH_IF_SUPPORTED(*it, InvalidIteratorMatcher());
  EXPECT_DEATH_IF_SUPPORTED(void(it == t.begin()), InvalidIteratorMatcher());
#ifdef ABSL_HAVE_ADDRESS_SANITIZER
  EXPECT_DEATH_IF_SUPPORTED(std::cout << *ptr, "heap-use-after-free");
#endif
}

TEST(Iterator, InvalidUseWithMoveCrashesWithSanitizers) {
  if (!SwisstableGenerationsEnabled()) GTEST_SKIP() << "Generations disabled.";

  NonSooIntTable t1, t2;
  t1.insert(1);
  auto it = t1.begin();
  // ptr will become invalidated on rehash.
  const auto* ptr = &*it;
  (void)ptr;

  t2 = std::move(t1);
  EXPECT_DEATH_IF_SUPPORTED(*it, InvalidIteratorMatcher());
  EXPECT_DEATH_IF_SUPPORTED(void(it == t2.begin()), InvalidIteratorMatcher());
#ifdef ABSL_HAVE_ADDRESS_SANITIZER
  EXPECT_DEATH_IF_SUPPORTED(std::cout << **ptr, "heap-use-after-free");
#endif
}

template <class TableType>
class InstanceTrackerTest : public testing::Test {};

using ::absl::test_internal::CopyableMovableInstance;
using ::absl::test_internal::InstanceTracker;

struct InstanceTrackerHash {
  size_t operator()(const CopyableMovableInstance& t) const {
    return absl::HashOf(t.value());
  }
};

using InstanceTrackerTableTypes = ::testing::Types<
    absl::node_hash_set<CopyableMovableInstance, InstanceTrackerHash>,
    absl::flat_hash_set<CopyableMovableInstance, InstanceTrackerHash>>;
TYPED_TEST_SUITE(InstanceTrackerTest, InstanceTrackerTableTypes);

TYPED_TEST(InstanceTrackerTest, EraseIfAll) {
  using Table = TypeParam;
  InstanceTracker tracker;
  for (int size = 0; size < 100; ++size) {
    Table t;
    for (int i = 0; i < size; ++i) {
      t.emplace(i);
    }
    absl::erase_if(t, [](const auto&) { return true; });
    ASSERT_EQ(t.size(), 0);
  }
  EXPECT_EQ(tracker.live_instances(), 0);
}

TYPED_TEST(InstanceTrackerTest, EraseIfNone) {
  using Table = TypeParam;
  InstanceTracker tracker;
  {
    Table t;
    for (size_t size = 0; size < 100; ++size) {
      absl::erase_if(t, [](const auto&) { return false; });
      ASSERT_EQ(t.size(), size);
      t.emplace(size);
    }
  }
  EXPECT_EQ(tracker.live_instances(), 0);
}

TYPED_TEST(InstanceTrackerTest, EraseIfPartial) {
  using Table = TypeParam;
  InstanceTracker tracker;
  for (int mod : {0, 1}) {
    for (int size = 0; size < 100; ++size) {
      SCOPED_TRACE(absl::StrCat(mod, " ", size));
      Table t;
      std::vector<CopyableMovableInstance> expected;
      for (int i = 0; i < size; ++i) {
        t.emplace(i);
        if (i % 2 != mod) {
          expected.emplace_back(i);
        }
      }
      absl::erase_if(t, [mod](const auto& x) { return x.value() % 2 == mod; });
      ASSERT_THAT(t, testing::UnorderedElementsAreArray(expected));
    }
  }
  EXPECT_EQ(tracker.live_instances(), 0);
}

TYPED_TEST(InstanceTrackerTest, SelfMoveAssignAndSelfSwap) {
  static_assert(sizeof(void*) < 8 ||
                    FitsInSooSlot(sizeof(CopyableMovableInstance),
                                  alignof(CopyableMovableInstance)),
                "missing SOO coverage on 64-bit");
  if (!FitsInSooSlot(sizeof(CopyableMovableInstance),
                     alignof(CopyableMovableInstance))) {
    GTEST_SKIP() << "CopyableMovableInstance does not fit in SOO slot";
  }
  using Table = TypeParam;
  static_assert(
      !absl::is_trivially_relocatable<CopyableMovableInstance>::value);

  InstanceTracker tracker;
  for (int size : {0, 1, 10}) {
    SCOPED_TRACE(size);
    Table t;
    for (int i = 0; i < size; ++i) t.emplace(i);

    tracker.ResetCopiesMovesSwaps();
    t.swap(t);
    using std::swap;
    swap(t, t);
    EXPECT_EQ(tracker.copies(), 0);
    EXPECT_EQ(tracker.moves(), 0);
    EXPECT_EQ(tracker.instances(), size);
    EXPECT_EQ(tracker.live_instances(), size);
    EXPECT_EQ(t.size(), size);

    tracker.ResetCopiesMovesSwaps();
    t = std::move(*&t);
    EXPECT_EQ(tracker.copies(), 0);
    EXPECT_EQ(tracker.moves(), 0);
    EXPECT_EQ(tracker.instances(), 0);
    EXPECT_EQ(tracker.live_instances(), 0);
    if (SwisstableGenerationsEnabled()) {
      // NOLINTNEXTLINE(bugprone-use-after-move)
      EXPECT_DEATH_IF_SUPPORTED(t.contains(CopyableMovableInstance(0)),
                                "self-move-assigned");
    }
  }
}

TEST(Table, EraseBeginEndResetsReservedGrowth) {
  bool frozen = false;
  BadHashFreezableIntTable t{FreezableAlloc<int64_t>(&frozen)};
  t.reserve(100);
  const size_t cap = t.capacity();
  frozen = true;  // no further allocs allowed

  for (int i = 0; i < 10; ++i) {
    // Create a long run (hash function returns constant).
    for (int j = 0; j < 100; ++j) t.insert(j);
    // Erase elements from the middle of the long run, which creates
    // tombstones.
    for (int j = 30; j < 60; ++j) t.erase(j);
    EXPECT_EQ(t.size(), 70);
    EXPECT_EQ(t.capacity(), cap);
    ASSERT_EQ(RawHashSetTestOnlyAccess::CountTombstones(t), 30);

    t.erase(t.begin(), t.end());

    EXPECT_EQ(t.size(), 0);
    EXPECT_EQ(t.capacity(), cap);
    ASSERT_EQ(RawHashSetTestOnlyAccess::CountTombstones(t), 0);
  }
}

TEST(Table, GenerationInfoResetsOnClear) {
  if (!SwisstableGenerationsEnabled()) GTEST_SKIP() << "Generations disabled.";

  NonSooIntTable t;
  for (int i = 0; i < 1000; ++i) t.insert(i);
  t.reserve(t.size() + 100);

  t.clear();

  t.insert(0);
  auto it = t.begin();
  t.insert(1);
  EXPECT_DEATH_IF_SUPPORTED(*it, InvalidIteratorMatcher());
}

TEST(Table, InvalidReferenceUseCrashesWithSanitizers) {
  if (!SwisstableGenerationsEnabled()) GTEST_SKIP() << "Generations disabled.";
#ifdef ABSL_HAVE_MEMORY_SANITIZER
  GTEST_SKIP() << "MSan fails to detect some of these rehashes.";
#endif

  NonSooIntTable t;
  t.insert(0);
  // Rehashing is guaranteed on every insertion while capacity is less than
  // RehashProbabilityConstant().
  int i = 0;
  while (t.capacity() <= RehashProbabilityConstant()) {
    ++i;
    EXPECT_DEATH_IF_SUPPORTED(
        {
          // ptr will become invalidated on rehash.
          const auto* ptr = &*t.begin();
          t.insert(i);
          std::cout << **ptr;
        },
        "use-after-free")
        << i;
    t.insert(i);
  }
}

TEST(Iterator, InvalidComparisonDifferentTables) {
  if (!SwisstableGenerationsEnabled()) GTEST_SKIP() << "Generations disabled.";

  NonSooIntTable t1, t2;
  NonSooIntTable::iterator default_constructed_iter;
  // We randomly use one of N empty generations for generations from empty
  // hashtables. In general, we won't always detect when iterators from
  // different empty hashtables are compared, but in this test case, we
  // should deterministically detect the error due to our randomness yielding
  // consecutive random generations.
  EXPECT_DEATH_IF_SUPPORTED(void(t1.end() == t2.end()),
                            "Invalid iterator comparison.*empty hashtables");
  EXPECT_DEATH_IF_SUPPORTED(void(t1.end() == default_constructed_iter),
                            "Invalid iterator comparison.*default-constructed");
  t1.insert(0);
  t1.insert(1);
  EXPECT_DEATH_IF_SUPPORTED(void(t1.begin() == t2.end()),
                            "Invalid iterator comparison.*empty hashtable");
  EXPECT_DEATH_IF_SUPPORTED(void(t1.begin() == default_constructed_iter),
                            "Invalid iterator comparison.*default-constructed");
  t2.insert(0);
  t2.insert(1);
  EXPECT_DEATH_IF_SUPPORTED(void(t1.begin() == t2.end()),
                            "Invalid iterator comparison.*end.. iterator");
  EXPECT_DEATH_IF_SUPPORTED(void(t1.begin() == t2.begin()),
                            "Invalid iterator comparison.*non-end");
}

template <typename Alloc>
using RawHashSetAlloc = raw_hash_set<IntPolicy, hash_default_hash<int64_t>,
                                     std::equal_to<int64_t>, Alloc>;

TEST(Table, AllocatorPropagation) { TestAllocPropagation<RawHashSetAlloc>(); }

struct CountedHash {
  explicit CountedHash(int* count) : count(count) {}
  size_t operator()(int64_t value) const {
    ++(*count);
    return static_cast<size_t>(value);
  }
  int* count = nullptr;
};

struct CountedHashIntTable
    : raw_hash_set<IntPolicy, CountedHash, std::equal_to<int>,
                   std::allocator<int>> {
  using Base = typename CountedHashIntTable::raw_hash_set;
  CountedHashIntTable() : Base(0, CountedHash(&count)) {}
  int count = 0;
};

TEST(Table, CountedHash) {
  // Verify that raw_hash_set does not compute redundant hashes.
#ifdef NDEBUG
  constexpr bool kExpectMinimumHashes = true;
#else
  constexpr bool kExpectMinimumHashes = false;
#endif
  if (!kExpectMinimumHashes) {
    GTEST_SKIP() << "Only run under NDEBUG: `assert` statements may cause "
                    "redundant hashing.";
  }
  // When the table is sampled, we need to hash on the first insertion.
  DisableSampling();

  using Table = CountedHashIntTable;
  auto HashCount = [](const Table& t) { return t.count; };
  {
    Table t;
    t.find(0);
    EXPECT_EQ(HashCount(t), 0);
  }
  {
    Table t;
    t.insert(1);
    t.find(1);
    EXPECT_EQ(HashCount(t), 0);
    t.erase(1);
    EXPECT_EQ(HashCount(t), 0);
    t.insert(1);
    t.insert(2);
    EXPECT_EQ(HashCount(t), 2);
  }
  {
    Table t;
    t.insert(3);
    EXPECT_EQ(HashCount(t), 0);
    auto node = t.extract(3);
    EXPECT_EQ(HashCount(t), 0);
    t.insert(std::move(node));
    EXPECT_EQ(HashCount(t), 0);
  }
  {
    Table t;
    t.emplace(5);
    EXPECT_EQ(HashCount(t), 0);
  }
  {
    Table src;
    src.insert(7);
    Table dst;
    dst.merge(src);
    EXPECT_EQ(HashCount(dst), 0);
  }
}

// IterateOverFullSlots doesn't support SOO.
TEST(Table, IterateOverFullSlotsEmpty) {
  NonSooIntTable t;
  using SlotType = NonSooIntTableSlotType;
  auto fail_if_any = [](const ctrl_t*, void* i) {
    FAIL() << "expected no slots " << **static_cast<SlotType*>(i);
  };
  for (size_t i = 2; i < 256; ++i) {
    t.reserve(i);
    container_internal::IterateOverFullSlots(
        RawHashSetTestOnlyAccess::GetCommon(t), sizeof(SlotType), fail_if_any);
  }
}

TEST(Table, IterateOverFullSlotsFull) {
  NonSooIntTable t;
  using SlotType = NonSooIntTableSlotType;

  std::vector<int64_t> expected_slots;
  t.insert(0);
  expected_slots.push_back(0);
  for (int64_t idx = 1; idx < 128; ++idx) {
    t.insert(idx);
    expected_slots.push_back(idx);

    std::vector<int64_t> slots;
    container_internal::IterateOverFullSlots(
        RawHashSetTestOnlyAccess::GetCommon(t), sizeof(SlotType),
        [&t, &slots](const ctrl_t* ctrl, void* slot) {
          SlotType* i = static_cast<SlotType*>(slot);
          ptrdiff_t ctrl_offset =
              ctrl - RawHashSetTestOnlyAccess::GetCommon(t).control();
          ptrdiff_t slot_offset = i - RawHashSetTestOnlyAccess::GetSlots(t);
          ASSERT_EQ(ctrl_offset, slot_offset);
          slots.push_back(**i);
        });
    EXPECT_THAT(slots, testing::UnorderedElementsAreArray(expected_slots));
  }
}

TEST(Table, IterateOverFullSlotsDeathOnRemoval) {
  if (!IsAssertEnabled()) GTEST_SKIP() << "Assertions not enabled.";

  auto iterate_with_reentrant_removal = [](int64_t size,
                                           int64_t reserve_size = -1) {
    if (reserve_size == -1) reserve_size = size;
    for (int64_t idx = 0; idx < size; ++idx) {
      NonSooIntTable t;
      using SlotType = NonSooIntTableSlotType;
      t.reserve(static_cast<size_t>(reserve_size));
      for (int val = 0; val <= idx; ++val) {
        t.insert(val);
      }

      container_internal::IterateOverFullSlots(
          RawHashSetTestOnlyAccess::GetCommon(t), sizeof(SlotType),
          [&t](const ctrl_t*, void* slot) {
            int64_t value = **static_cast<SlotType*>(slot);
            // Erase the other element from 2*k and 2*k+1 pair.
            t.erase(value ^ 1);
          });
    }
  };

  EXPECT_DEATH_IF_SUPPORTED(iterate_with_reentrant_removal(128),
                            "hash table was modified unexpectedly");
  // Removal will likely happen in a different group.
  EXPECT_DEATH_IF_SUPPORTED(iterate_with_reentrant_removal(14, 1024 * 16),
                            "hash table was modified unexpectedly");
  // Removal will happen in the same group.
  EXPECT_DEATH_IF_SUPPORTED(iterate_with_reentrant_removal(static_cast<int64_t>(
                                CapacityToGrowth(Group::kWidth - 1))),
                            "hash table was modified unexpectedly");
}

TEST(Table, IterateOverFullSlotsDeathOnInsert) {
  if (!IsAssertEnabled()) GTEST_SKIP() << "Assertions not enabled.";

  auto iterate_with_reentrant_insert = [](int64_t reserve_size,
                                          int64_t size_divisor = 2) {
    int64_t size = reserve_size / size_divisor;
    for (int64_t idx = 1; idx <= size; ++idx) {
      NonSooIntTable t;
      using SlotType = NonSooIntTableSlotType;
      t.reserve(static_cast<size_t>(reserve_size));
      for (int val = 1; val <= idx; ++val) {
        t.insert(val);
      }

      container_internal::IterateOverFullSlots(
          RawHashSetTestOnlyAccess::GetCommon(t), sizeof(SlotType),
          [&t](const ctrl_t*, void* slot) {
            int64_t value = **static_cast<SlotType*>(slot);
            t.insert(-value);
          });
    }
  };

  EXPECT_DEATH_IF_SUPPORTED(iterate_with_reentrant_insert(128),
                            "hash table was modified unexpectedly");
  // Insert will likely happen in a different group.
  EXPECT_DEATH_IF_SUPPORTED(iterate_with_reentrant_insert(1024 * 16, 1024 * 2),
                            "hash table was modified unexpectedly");
  // Insert will happen in the same group.
  EXPECT_DEATH_IF_SUPPORTED(iterate_with_reentrant_insert(static_cast<int64_t>(
                                CapacityToGrowth(Group::kWidth - 1))),
                            "hash table was modified unexpectedly");
}

TEST(SooTable, Basic) {
  bool frozen = true;
  FreezableSizedValueSooTable<8> t{
      FreezableAlloc<FreezableSizedValueSooTable<8>::value_type>(&frozen)};
  if (t.capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }

  t.insert(0);
  EXPECT_EQ(t.capacity(), 1);
  auto it = t.find(0);
  EXPECT_EQ(it, t.begin());
  ASSERT_NE(it, t.end());
  EXPECT_EQ(*it, 0);
  EXPECT_EQ(++it, t.end());
  EXPECT_EQ(t.find(1), t.end());
  EXPECT_EQ(t.size(), 1);

  t.erase(0);
  EXPECT_EQ(t.size(), 0);
  t.insert(1);
  it = t.find(1);
  EXPECT_EQ(it, t.begin());
  ASSERT_NE(it, t.end());
  EXPECT_EQ(*it, 1);

  t.clear();
  EXPECT_EQ(t.size(), 0);
}

TEST(Table, RehashToSooUnsampled) {
  SooIntTable t;
  if (t.capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }

  // We disable hashtablez sampling for this test to ensure that the table isn't
  // sampled. When the table is sampled, it won't rehash down to SOO.
  DisableSampling();

  t.reserve(100);
  t.insert(0);
  EXPECT_EQ(*t.begin(), 0);

  t.rehash(0);  // Rehash back down to SOO table.

  EXPECT_EQ(t.capacity(), SooCapacity());
  EXPECT_EQ(t.size(), 1);
  EXPECT_EQ(*t.begin(), 0);
  EXPECT_EQ(t.find(0), t.begin());
  EXPECT_EQ(t.find(1), t.end());
}

TEST(Table, ReserveToNonSoo) {
  for (size_t reserve_capacity : {2u, 8u, 100000u}) {
    SooIntTable t;
    t.insert(0);

    t.reserve(reserve_capacity);

    EXPECT_EQ(t.find(0), t.begin());
    EXPECT_EQ(t.size(), 1);
    EXPECT_EQ(*t.begin(), 0);
    EXPECT_EQ(t.find(1), t.end());
  }
}

struct InconsistentHashEqType {
  InconsistentHashEqType(int v1, int v2) : v1(v1), v2(v2) {}
  template <typename H>
  friend H AbslHashValue(H h, InconsistentHashEqType t) {
    return H::combine(std::move(h), t.v1);
  }
  bool operator==(InconsistentHashEqType t) const { return v2 == t.v2; }
  int v1, v2;
};

TEST(Iterator, InconsistentHashEqFunctorsValidation) {
  if (!IsAssertEnabled()) GTEST_SKIP() << "Assertions not enabled.";

  ValueTable<InconsistentHashEqType> t;
  for (int i = 0; i < 10; ++i) t.insert({i, i});
  // We need to find/insert multiple times to guarantee that we get the
  // assertion because it's possible for the hash to collide with the inserted
  // element that has v2==0. In those cases, the new element won't be inserted.
  auto find_conflicting_elems = [&] {
    for (int i = 100; i < 20000; ++i) {
      EXPECT_EQ(t.find({i, 0}), t.end());
    }
  };
  EXPECT_DEATH_IF_SUPPORTED(find_conflicting_elems(),
                            "hash/eq functors are inconsistent.");
  auto insert_conflicting_elems = [&] {
    for (int i = 100; i < 20000; ++i) {
      EXPECT_EQ(t.insert({i, 0}).second, false);
    }
  };
  EXPECT_DEATH_IF_SUPPORTED(insert_conflicting_elems(),
                            "hash/eq functors are inconsistent.");
}

struct ConstructCaller {
  explicit ConstructCaller(int v) : val(v) {}
  ConstructCaller(int v, absl::FunctionRef<void()> func) : val(v) { func(); }
  template <typename H>
  friend H AbslHashValue(H h, const ConstructCaller& d) {
    return H::combine(std::move(h), d.val);
  }
  bool operator==(const ConstructCaller& c) const { return val == c.val; }

  int val;
};

struct DestroyCaller {
  explicit DestroyCaller(int v) : val(v) {}
  DestroyCaller(int v, absl::FunctionRef<void()> func)
      : val(v), destroy_func(func) {}
  DestroyCaller(DestroyCaller&& that)
      : val(that.val), destroy_func(std::move(that.destroy_func)) {
    that.Deactivate();
  }
  ~DestroyCaller() {
    if (destroy_func) (*destroy_func)();
  }
  void Deactivate() { destroy_func = std::nullopt; }

  template <typename H>
  friend H AbslHashValue(H h, const DestroyCaller& d) {
    return H::combine(std::move(h), d.val);
  }
  bool operator==(const DestroyCaller& d) const { return val == d.val; }

  int val;
  std::optional<absl::FunctionRef<void()>> destroy_func;
};

TEST(Table, ReentrantCallsFail) {
#ifdef NDEBUG
  GTEST_SKIP() << "Reentrant checks only enabled in debug mode.";
#else
  {
    ValueTable<ConstructCaller> t;
    t.insert(ConstructCaller{0});
    auto erase_begin = [&] { t.erase(t.begin()); };
    EXPECT_DEATH_IF_SUPPORTED(t.emplace(1, erase_begin), "");
  }
  {
    ValueTable<DestroyCaller> t;
    t.insert(DestroyCaller{0});
    auto find_0 = [&] { t.find(DestroyCaller{0}); };
    t.insert(DestroyCaller{1, find_0});
    for (int i = 10; i < 20; ++i) t.insert(DestroyCaller{i});
    EXPECT_DEATH_IF_SUPPORTED(t.clear(), "");
    for (auto& elem : t) elem.Deactivate();
  }
  {
    ValueTable<DestroyCaller> t;
    t.insert(DestroyCaller{0});
    auto insert_1 = [&] { t.insert(DestroyCaller{1}); };
    t.insert(DestroyCaller{1, insert_1});
    for (int i = 10; i < 20; ++i) t.insert(DestroyCaller{i});
    EXPECT_DEATH_IF_SUPPORTED(t.clear(), "");
    for (auto& elem : t) elem.Deactivate();
  }
#endif
}

TEST(Table, DestroyedCallsFail) {
  if (!SwisstableGenerationsOrDebugEnabled()) {
    GTEST_SKIP() << "Validation not enabled.";
  }
#if !defined(__clang__) && defined(__GNUC__)
  GTEST_SKIP() << "Flaky on GCC.";
#elif defined(ABSL_HAVE_THREAD_SANITIZER)
  GTEST_SKIP() << "Fails on TSan.";
  // Note: we use else rather than endif here to avoid unreachable code errors.
#else
  std::optional<IntTable> t;
  t.emplace({1});
  IntTable* t_ptr = &*t;
  EXPECT_TRUE(t_ptr->contains(1));
  t.reset();
  EXPECT_DEATH_IF_SUPPORTED(
      t_ptr->contains(1),
      AnyOf(HasSubstr("destroyed hash table"), HasSubstr("use-after-free"),
            HasSubstr("use-of-uninitialized-value")));

#endif  // ABSL_HAVE_THREAD_SANITIZER
}

TEST(Table, DestroyedCallsFailDuringDestruction) {
  if (!SwisstableGenerationsOrDebugEnabled()) {
    GTEST_SKIP() << "Validation not enabled.";
  }
#if !defined(__clang__) && defined(__GNUC__)
  GTEST_SKIP() << "Flaky on GCC.";
#endif
#if defined(ABSL_HAVE_ADDRESS_SANITIZER) && defined(NDEBUG)
  // TODO(b/487002780): see if we can re-enable this test in opt-ASan mode.
  GTEST_SKIP() << "Fails to die in opt ASAN.";
#endif
  // When EXPECT_DEATH_IF_SUPPORTED is not executed, the code after it is not
  // executed as well.
  // We need to destruct the table correctly in such a case.
  // Must be defined before the table for correct destruction order.
  bool do_lookup = false;

  using Table = absl::flat_hash_map<int, std::shared_ptr<int>>;
  std::optional<Table> t = Table();
  Table* t_ptr = &*t;
  auto destroy = [&](int* ptr) {
    if (do_lookup) {
      ASSERT_TRUE(t_ptr->contains(*ptr));
    }
    delete ptr;
  };
  t->insert({0, std::shared_ptr<int>(new int(0), destroy)});
  auto destroy_with_lookup = [&] {
    do_lookup = true;
    t.reset();
  };
  EXPECT_DEATH_IF_SUPPORTED(destroy_with_lookup(),
                            AnyOf(HasSubstr("destroyed hash table"),
                                  HasSubstr("Reentrant container access")));
}

TEST(Table, MovedFromCallsFail) {
  if (!SwisstableGenerationsEnabled()) {
    GTEST_SKIP() << "Moved-from checks only enabled in sanitizer mode.";
    return;
  }

  {
    [[maybe_unused]] IntTable t1, t2, t3;
    t1.insert(1);
    t2 = std::move(t1);
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(t1.contains(1), "moved-from");
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(t1.swap(t3), "moved-from");
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(t1.merge(t3), "moved-from");
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(IntTable{t1}, "moved-from");
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(t1.begin(), "moved-from");
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(t1.end(), "moved-from");
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(t1.size(), "moved-from");
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(t1.reserve(10), "moved-from");
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(t1.rehash(10), "moved-from");
  }
  {
    [[maybe_unused]] IntTable t1;
    t1.insert(1);
    [[maybe_unused]] IntTable t2(std::move(t1));
    // NOLINTNEXTLINE(bugprone-use-after-move)
    EXPECT_DEATH_IF_SUPPORTED(t1.contains(1), "moved-from");
    t1.clear();  // Clearing a moved-from table is allowed.
  }
  {
    // Test that using a table (t3) that was moved-to from a moved-from table
    // (t1) fails.
    [[maybe_unused]] IntTable t1, t2, t3;
    t1.insert(1);
    t2 = std::move(t1);
    // NOLINTNEXTLINE(bugprone-use-after-move)
    t3 = std::move(t1);
    EXPECT_DEATH_IF_SUPPORTED(t3.contains(1), "moved-from");
  }
}

TEST(Table, MaxValidSize) {
  IntTable t;
  EXPECT_EQ(
      MaxValidSize(sizeof(IntTable::key_type), sizeof(IntTable::value_type)),
      t.max_size());
  if constexpr (sizeof(size_t) == 8) {
    EXPECT_EQ(SizeToCapacity(MaxStorableSize()), kMaxNumPositions - 1);
    for (size_t i = 0; i < 35; ++i) {
      SCOPED_TRACE(i);
      size_t slot_size = size_t{1} << i;
      size_t key_size = slot_size;
      size_t max_size = MaxValidSize(key_size, slot_size);
      ASSERT_LT(max_size, uint64_t{1} << 60);
      size_t max_capacity = SizeToCapacity(max_size);
      if (key_size <= 4) {
        ASSERT_EQ(max_size, uint64_t{1} << 8 * key_size);
      } else if (i <= 21) {
        // Small slot sizes are limited only by `MaxStorableSize()`.
        ASSERT_EQ(max_size, MaxStorableSize());
      }
      ASSERT_LE(max_size, MaxSizeAtMaxValidCapacity(slot_size));
      ASSERT_LE(max_size, MaxStorableSize());
      ASSERT_LT(absl::uint128(max_size) * slot_size, uint64_t{1} << 63);
      ASSERT_LT(absl::uint128(max_capacity) * slot_size, uint64_t{1} << 63);
      if (max_capacity > 0) {
        RawHashSetLayout layout(max_capacity, slot_size, /*slot_align_mask=*/0,
                                /*has_infoz=*/true,
                                /*blocked_element_count=*/0);
        ASSERT_GT(layout.alloc_size(), layout.slot_offset());
      }
    }
    constexpr size_t kThresholdSlotSize =
        CapacityToGrowth(MaxValidCapacity()) / MaxStorableSize();
    EXPECT_EQ(MaxValidSize(kThresholdSlotSize, kThresholdSlotSize),
              MaxStorableSize());
    EXPECT_LT(MaxValidSize(kThresholdSlotSize + 1, kThresholdSlotSize + 1),
              MaxStorableSize());
  }
  EXPECT_LT(MaxValidSize</*kSizeOfSizeT=*/4>(1, 1), 1 << 30);
  EXPECT_LT(MaxValidSize</*kSizeOfSizeT=*/4>(2, 2), 1 << 29);
  for (size_t i = 0; i < 29; ++i) {
    SCOPED_TRACE(i);
    size_t slot_size = size_t{1} << i;
    size_t key_size = slot_size;
    size_t max_size = MaxValidSize</*kSizeOfSizeT=*/4>(key_size, slot_size);
    ASSERT_LT(max_size, 1 << 30);
    size_t max_capacity = SizeToCapacity(max_size);
    ASSERT_LT(uint64_t{max_capacity} * slot_size, size_t{1} << 31);
    if (key_size < 4) {
      ASSERT_EQ(max_size, uint64_t{1} << 8 * key_size);
    } else {
      ASSERT_GT(max_capacity, (1 << 29) / slot_size);
    }
    ASSERT_LT(max_capacity * slot_size, size_t{1} << 31);
  }
}

// Tests that reserving enough space for more than the max number of unique keys
// doesn't crash and we end up with the capacity reserved for the max size.
TEST(Table, MaxSizeOverflowUniqueKeys) {
  absl::flat_hash_set<uint8_t> t8;
  t8.reserve(1 << 9);
  EXPECT_GE(t8.capacity(), ReservedSizeToCapacity(t8.max_size()));
  EXPECT_LE(t8.capacity(), SizeToCapacity(t8.max_size()));
  absl::flat_hash_set<uint16_t> t16;
  t16.reserve(1 << 17);
  EXPECT_GE(t16.capacity(), ReservedSizeToCapacity(t16.max_size()));
  EXPECT_LE(t16.capacity(), SizeToCapacity(t16.max_size()));
}

// TODO(b/397453582): Remove support for const hasher and remove this test.
TEST(Table, ConstLambdaHash) {
  int64_t multiplier = 17;
  // Make sure that code compiles and work OK with non-empty hasher with const
  // qualifier.
  const auto hash = [multiplier](SizedValue<64> value) -> size_t {
    return static_cast<size_t>(static_cast<int64_t>(value) * multiplier);
  };
  static_assert(!std::is_empty_v<decltype(hash)>);
  absl::flat_hash_set<SizedValue<64>, decltype(hash)> t(0, hash);
  t.insert(1);
  EXPECT_EQ(t.size(), 1);
  EXPECT_EQ(t.find(1), t.begin());
  EXPECT_EQ(t.find(2), t.end());
  t.insert(2);
  EXPECT_EQ(t.size(), 2);
  EXPECT_NE(t.find(1), t.end());
  EXPECT_NE(t.find(2), t.end());
  EXPECT_EQ(t.find(3), t.end());
}

struct ZeroHash {
  template <typename T>
  size_t operator()(T) const {
    return 0;
  }
};

// We use unaligned value to verify that no padding is accidentally used during
// growth.
class UnalignedInt32 {
 public:
  UnalignedInt32() = default;
  UnalignedInt32(uint32_t x) {  // NOLINT: implicit conversion
    std::memcpy(x_, &x, sizeof(uint32_t));
  }

  bool operator==(UnalignedInt32 other) const {
    return static_cast<uint32_t>(*this) == static_cast<uint32_t>(other);
  }
  bool operator==(uint32_t other) const {
    return static_cast<uint32_t>(*this) == other;
  }
  operator uint32_t() const {  // NOLINT: implicit conversion
    uint32_t result;
    std::memcpy(&result, x_, 4);
    return result;
  }

 private:
  uint8_t x_[4];
};

static_assert(sizeof(UnalignedInt32) == 4);
static_assert(alignof(UnalignedInt32) == 1);

// This test is imitating growth of a very big table and triggers all buffer
// overflows.
// We try to insert all elements into the first probe group.
// So the resize codepath in test does the following:
// 1. Insert 16 elements into the first probe group. No other elements will be
//    inserted into the first probe group.
// 2. There will be enough elements to fill up the local buffer even for
//    encoding with 4 bytes.
// 3. After local buffer is full, we will fill up the control buffer till
//    some point.
// 4. Then a few times we will extend control buffer end.
// 5. Finally we will catch up and go to overflow codepath.
TEST(Table, GrowExtremelyLargeTable) {
  // ProbedItem8Bytes causes OOMs on some platforms so we use ProbedItem4Bytes.
  constexpr size_t kTargetCapacity =
#if defined(__wasm__) || defined(__asmjs__) || defined(__i386__) || \
    defined(_MSC_VER) || defined(ABSL_HAVE_THREAD_SANITIZER) ||     \
    defined(ABSL_HAVE_MEMORY_SANITIZER) ||                          \
    (!defined(__clang__) && defined(__GNUC__))
      NextCapacity(ProbedItem4Bytes::kMaxNewCapacity);
#else
      NextCapacity(ProbedItem8Bytes::kMaxNewCapacity);
#endif

  DisableSampling();
  absl::flat_hash_set<UnalignedInt32, ZeroHash> t(21);
  CommonFields& common = RawHashSetTestOnlyAccess::GetCommon(t);
  // Set 0 seed so that H1 is always 0.
  common.set_no_seed_for_testing();
  ASSERT_EQ(H1(t.hash_function()(75)), 0);
  uint8_t inserted_till = 210;
  for (uint8_t i = 0; i < inserted_till; ++i) {
    t.insert(i);
  }
  for (uint8_t i = 0; i < inserted_till; ++i) {
    ASSERT_TRUE(t.contains(i));
  }

  for (size_t cap = t.capacity(); cap < kTargetCapacity;
       cap = NextCapacity(cap)) {
    ASSERT_EQ(t.capacity(), cap);
    // Block upto 100 elements to test that kMarkedForSlowTransfer elements do
    // not conflict with blocked elements.
    for (size_t i = cap - 1, growth_left = common.GetGrowthLeftTotalSlow(cap),
                blocked = 0;
         i > cap / 2; --i) {
      if (common.control()[i] == ctrl_t::kEmpty && growth_left > 1) {
        growth_left--;
        blocked++;
        common.control()[i] = ctrl_t::kSentinel;
        if (blocked > 100) break;
      }
    }
    // Update growth info to force resize on the next insert. This way we avoid
    // having to insert many elements.
    common.InitGrowthLeftNoDeleted(/*growth_left=*/0, cap);
    t.insert(inserted_till++);
    ASSERT_EQ(t.capacity(), NextCapacity(cap));
    for (uint8_t i = 0; i < inserted_till; ++i) {
      ASSERT_TRUE(t.contains(i));
    }
  }
  EXPECT_EQ(t.capacity(), kTargetCapacity);
}

TEST(Table, PointerConversionCount) {
  DisableSampling();

  struct Base {};
  struct Derived : Base {};

  struct ConvertibleToPtr {
    explicit ConvertibleToPtr(Derived* v) : value(v) {}
    ConvertibleToPtr(const ConvertibleToPtr&) = delete;
    ConvertibleToPtr& operator=(const ConvertibleToPtr&) = delete;

    operator Derived*() const {
      ++num_conversions;
      return value;
    }

    Derived* value;
    mutable int num_conversions = 0;
  };

  Derived a, b, c, z;
  absl::flat_hash_set<const Base*> t;

  // Empty table: no conversion to pointer.
  {
    ConvertibleToPtr k{&a};
    EXPECT_EQ(t.find(k), t.end());
    EXPECT_EQ(k.num_conversions, 0);
  }

  // Single-element table: 1 conversion to pointer.
  t.insert(&a);
  {
    ConvertibleToPtr k{&a};
    EXPECT_NE(t.find(k), t.end());
    EXPECT_EQ(k.num_conversions, 1);
  }
  {
    ConvertibleToPtr k{&b};
    EXPECT_EQ(t.find(k), t.end());
    EXPECT_EQ(k.num_conversions, 1);
  }

  // Many-element table: 1 conversion to pointer (would be 2 on hits without
  // FindLargeKey canonicalization).
  t.insert(&b);
  t.insert(&c);
  ASSERT_FALSE(RawHashSetTestOnlyAccess::GetCommon(t).is_small());
  {
    ConvertibleToPtr k{&a};
    EXPECT_NE(t.find(k), t.end());
    EXPECT_EQ(k.num_conversions, 1);
  }
  {
    ConvertibleToPtr k{&z};
    EXPECT_EQ(t.find(k), t.end());
    EXPECT_EQ(k.num_conversions, 1);
  }
  {
    ConvertibleToPtr k{&a};
    EXPECT_FALSE(t.emplace(k).second);
    EXPECT_EQ(k.num_conversions, 1);
  }
}

enum class EnumPtr : uintptr_t {};
enum class Enum64 : int64_t {};

template <class Table>
const PolicyFunctions* GetPolicyFunctionsPtr() {
  return &RawHashSetTestOnlyAccess::GetPolicyFunctions<Table>();
}

TEST(Table, PolicyFunctionsAreSharedForRelocatableSlots) {
  // Tables with the same slot layout and type erased slot hash function share
  // a single `PolicyFunctions` instance. Use pointer-sized integers so that
  // `alignof(slot_type) <= alignof(size_t)` and `sizeof(EnumPtr) ==
  // sizeof(const void*)` on both 32-bit and 64-bit platforms.
  const PolicyFunctions* intptr_pair_policy =
      GetPolicyFunctionsPtr<absl::flat_hash_map<intptr_t, intptr_t>>();
  EXPECT_EQ(intptr_pair_policy,
            (GetPolicyFunctionsPtr<absl::flat_hash_map<uintptr_t, EnumPtr>>()));
  EXPECT_EQ(
      intptr_pair_policy,
      (GetPolicyFunctionsPtr<absl::flat_hash_map<EnumPtr, const void*>>()));
  EXPECT_EQ(
      intptr_pair_policy,
      (GetPolicyFunctionsPtr<absl::flat_hash_map<const void*, intptr_t>>()));

  // Different slot size.
  EXPECT_NE(intptr_pair_policy,
            (GetPolicyFunctionsPtr<absl::flat_hash_map<int8_t, int8_t>>()));
  // Same slot size, but different slot hash function.
  EXPECT_NE(intptr_pair_policy,
            GetPolicyFunctionsPtr<absl::flat_hash_set<absl::string_view>>());
  // Custom allocators have a distinct `AllocPolicy`, so `PolicyFunctions` is
  // not shared, but the transfer function is still shared.
  using CustomAllocTable = absl::flat_hash_map<
      intptr_t, intptr_t, absl::Hash<intptr_t>, std::equal_to<intptr_t>,
      CountingAllocator<std::pair<const intptr_t, intptr_t>>>;
  EXPECT_NE(intptr_pair_policy, GetPolicyFunctionsPtr<CustomAllocTable>());
  EXPECT_EQ(intptr_pair_policy->transfer_unprobed_elements_to_next_capacity,
            GetPolicyFunctionsPtr<CustomAllocTable>()
                ->transfer_unprobed_elements_to_next_capacity);
}

TEST(Table, GrowthWithSharedPolicyFunctions) {
  // Exercise the shared transfer function across the growth paths from SOO up
  // to a few resizes, including probed elements, for a few layouts.
  const auto test = [](auto table) {
    constexpr int kCount = 25;
    using T = decltype(table);
    using V = typename T::key_type;
    for (int i = 0; i < kCount; ++i) {
      table.insert(static_cast<V>(i));
      ASSERT_EQ(table.size(), static_cast<size_t>(i + 1));
    }
    for (int i = 0; i < kCount; ++i) {
      ASSERT_TRUE(table.contains(static_cast<V>(i))) << i;
    }
    ASSERT_FALSE(table.contains(static_cast<V>(kCount)));
  };
  test(absl::flat_hash_set<int8_t>());
  test(absl::flat_hash_set<int16_t>());
  test(absl::flat_hash_set<int32_t>());
  test(absl::flat_hash_set<int64_t>());
  test(absl::flat_hash_set<Enum64>());
  // Non-canonical hasher that forces probing on every growth.
  test(absl::flat_hash_set<int32_t, ZeroHash>());
}

TEST(Table, SmallerReservePreservesPriorReservationAndDoesNotUnderflow) {
  {
    // A smaller reserve(M) after reserve(N) (with size <= M < N) must not
    // shrink reserved_growth_ or reservation_size_ below the active N-element
    // guarantee.
    IntTable t;
    t.reserve(20);
    t.insert(0);
    t.insert(1);
    const int64_t* p0 = &*t.find(0);
    t.reserve(5);
    for (int i = 2; i < 20; ++i) {
      t.insert(i);
    }
    EXPECT_EQ(&*t.find(0), p0);

    // erase(begin(), end()) must restore reserved_growth_ to 20, not 5.
    t.erase(t.begin(), t.end());
    t.insert(0);
    p0 = &*t.find(0);
    for (int i = 1; i < 20; ++i) {
      t.insert(i);
    }
    EXPECT_EQ(&*t.find(0), p0);
  }
  {
    // reserve(size - 1) must not underflow reserved_growth_ to
    // kReservedGrowthJustRanOut and force a spurious rehash on the next insert.
    IntTable t;
    t.reserve(20);
    for (int i = 0; i < 10; ++i) {
      t.insert(i);
    }
    const int64_t* p0 = &*t.find(0);
    t.reserve(9);
    t.insert(10);
    EXPECT_EQ(&*t.find(0), p0);
  }
  if (SwisstableGenerationsEnabled()) {
    // reserve(size - 2) on an unreserved table must not wrap reserved_growth_
    // to ~size_t{0} - 1 and suppress iterator-invalidation generation checks.
    IntTable t;
    for (int i = 0; i < 4; ++i) {
      t.insert(i);
    }
    t.reserve(2);
    auto it = t.begin();
    t.insert(4);
    EXPECT_DEATH_IF_SUPPORTED((void)*it, InvalidIteratorMatcher());
  }
}

TEST(Table, RehashZeroClearsStaleReservation) {
  if (!SwisstableGenerationsEnabled()) {
    GTEST_SKIP() << "Generations disabled.";
  }
  IntTable t;
  t.reserve(50);
  t.insert(1);
  t.insert(2);
  t.rehash(0);
  // After shrinking via rehash(0), subsequent insertions are no longer covered
  // by the old reserve(50) guarantee and must advance the generation counter.
  auto it = t.begin();
  t.insert(3);
  EXPECT_DEATH_IF_SUPPORTED((void)*it, InvalidIteratorMatcher());
}

TEST(Table, GtlReclaimExcessCapacityEmptySoo) {
  // Small slot type (`sizeof(slot_type) <= 4`) guarantees SOO on both 32-bit
  // and 64-bit platforms.
  absl::flat_hash_map<uint8_t, uint8_t> soo_map;
  for (int i = 0; i < 200; ++i) {
    soo_map[static_cast<uint8_t>(i)] = static_cast<uint8_t>(i * 2);
  }
  EXPECT_GT(soo_map.capacity(), 100);
  for (int i = 0; i < 200; ++i) {
    soo_map.erase(static_cast<uint8_t>(i));
  }
  EXPECT_TRUE(soo_map.empty());
  EXPECT_GT(soo_map.capacity(), 100);

  GtlReclaimExcessCapacity(soo_map);
  EXPECT_TRUE(soo_map.empty());
  EXPECT_LE(soo_map.capacity(), NextCapacity(SooCapacity()));

  // Back-to-back call on an already compacted empty SOO table is a no-op.
  const size_t compacted_soo_cap = soo_map.capacity();
  GtlReclaimExcessCapacity(soo_map);
  EXPECT_EQ(soo_map.capacity(), compacted_soo_cap);
}

TEST(Table, GtlReclaimExcessCapacityEmptyNonSoo) {
  NonSooIntTable non_soo;
  for (int i = 0; i < 200; ++i) {
    non_soo.insert(i);
  }
  for (int i = 0; i < 200; ++i) {
    non_soo.erase(i);
  }
  EXPECT_TRUE(non_soo.empty());
  EXPECT_GT(non_soo.capacity(), 100);

  GtlReclaimExcessCapacity(non_soo);
  EXPECT_TRUE(non_soo.empty());
  EXPECT_EQ(non_soo.capacity(), 0);

  // Back-to-back call on an already empty non-SOO table is a no-op.
  GtlReclaimExcessCapacity(non_soo);
  EXPECT_EQ(non_soo.capacity(), 0);
}

TEST(Table, GtlReclaimExcessCapacitySingleElementSoo) {
  absl::flat_hash_set<uint8_t> soo_set;
  for (int i = 0; i < 200; ++i) {
    soo_set.insert(static_cast<uint8_t>(i));
  }
  const size_t peak_capacity = soo_set.capacity();
  EXPECT_GT(peak_capacity, 100);

  for (int i = 1; i < 200; ++i) {
    soo_set.erase(static_cast<uint8_t>(i));
  }
  EXPECT_EQ(soo_set.size(), 1);
  EXPECT_EQ(soo_set.capacity(), peak_capacity);

  GtlReclaimExcessCapacity(soo_set);
  EXPECT_THAT(soo_set, UnorderedElementsAre(0));
  // Unsampled SOO tables shrink to inline SOO (`1`); sampled SOO tables retain
  // `NextCapacity(SooCapacity())` (`3`).
  EXPECT_LE(soo_set.capacity(), NextCapacity(SooCapacity()));

  const size_t compacted_soo_cap = soo_set.capacity();
  GtlReclaimExcessCapacity(soo_set);
  EXPECT_EQ(soo_set.capacity(), compacted_soo_cap);
}

TEST(Table, GtlReclaimExcessCapacitySingleElementNonSoo) {
  StringTable non_soo_map;
  for (int i = 0; i < 200; ++i) {
    non_soo_map.emplace(std::to_string(i), "payload");
  }
  EXPECT_GT(non_soo_map.capacity(), 100);
  for (int i = 1; i < 200; ++i) {
    non_soo_map.erase(std::to_string(i));
  }
  EXPECT_EQ(non_soo_map.size(), 1);

  GtlReclaimExcessCapacity(non_soo_map);
  const size_t compacted_non_soo_cap = non_soo_map.capacity();
  EXPECT_EQ(compacted_non_soo_cap, NextCapacity(SizeToCapacity(1)));
  const std::string* val_ptr_before = &non_soo_map.find("0")->second;
  // Back-to-back call on a compacted 1-element non-SOO table must not rehash or
  // invalidate references.
  GtlReclaimExcessCapacity(non_soo_map);
  EXPECT_EQ(non_soo_map.capacity(), compacted_non_soo_cap);
  EXPECT_EQ(&non_soo_map.find("0")->second, val_ptr_before);
}

TEST(Table, GtlReclaimExcessCapacityThreshold) {
  absl::flat_hash_map<int, int> map;
  map.reserve(100);
  const size_t peak_capacity = map.capacity();
  const size_t compacted_capacity =
      PreviousCapacity(NormalizeCapacity(peak_capacity - 1));
  const size_t shrink_size =
      CapacityToGrowth(PreviousCapacity(compacted_capacity));
  const size_t no_shrink_size = shrink_size + 1;

  for (int i = 0; i < static_cast<int>(no_shrink_size); ++i) {
    map[i] = i;
  }
  GtlReclaimExcessCapacity(map);
  EXPECT_EQ(map.capacity(), peak_capacity);

  // Removing one more element crosses the shrink threshold and compacts to
  // `NextCapacity(SizeToCapacity(shrink_size))`.
  map.erase(static_cast<int>(no_shrink_size - 1));
  EXPECT_EQ(map.size(), shrink_size);
  GtlReclaimExcessCapacity(map);
  EXPECT_EQ(map.capacity(), compacted_capacity);
}

TEST(Table, GtlReclaimExcessCapacityPreservesGrowthHeadroom) {
  StringTable table;
  table.reserve(100);
  for (int i = 0; i < 20; ++i) {
    table.emplace(std::to_string(i), "payload");
  }
  const size_t peak_capacity = table.capacity();

  GtlReclaimExcessCapacity(table);
  const size_t compacted_capacity = table.capacity();
  EXPECT_LT(compacted_capacity, peak_capacity);
  EXPECT_EQ(compacted_capacity, NextCapacity(SizeToCapacity(table.size())));
  const std::string* val_ptr = &table.find("0")->second;

  // Calling again without intervening mutations does not rehash again.
  GtlReclaimExcessCapacity(table);
  EXPECT_EQ(table.capacity(), compacted_capacity);
  EXPECT_EQ(&table.find("0")->second, val_ptr);

  // Inserting and erasing elements around the compacted size does not rehash.
  table.emplace("extra", "payload");
  EXPECT_EQ(table.capacity(), compacted_capacity);
  if (!SwisstableGenerationsEnabled()) {
    EXPECT_EQ(&table.find("0")->second, val_ptr);
  }
  val_ptr = &table.find("0")->second;
  table.erase("extra");
  GtlReclaimExcessCapacity(table);
  EXPECT_EQ(table.capacity(), compacted_capacity);
  EXPECT_EQ(&table.find("0")->second, val_ptr);
}

TEST(Table, GtlReclaimExcessCapacityBelowMinimumCapacityDoesNotShrink) {
  StringTable small_map;
  small_map.reserve(5);
  small_map.emplace("a", "1");
  const size_t initial_capacity = small_map.capacity();
  ASSERT_TRUE(is_single_group(initial_capacity));
  ASSERT_GT(initial_capacity, NextCapacity(SizeToCapacity(small_map.size())));
  const std::string* val_ptr = &small_map.find("a")->second;
  GtlReclaimExcessCapacity(small_map);
  EXPECT_EQ(small_map.capacity(), initial_capacity);
  EXPECT_EQ(&small_map.find("a")->second, val_ptr);

  absl::flat_hash_set<uint8_t> small_soo;
  small_soo.insert(1);
  small_soo.insert(2);
  small_soo.erase(2);
  const size_t initial_soo_capacity = small_soo.capacity();
  ASSERT_TRUE(is_single_group(initial_soo_capacity));
  ASSERT_GT(initial_soo_capacity, SooCapacity());
  GtlReclaimExcessCapacity(small_soo);
  EXPECT_EQ(small_soo.capacity(), initial_soo_capacity);
}

#if defined(ABSL_INTERNAL_HASHTABLEZ_SAMPLE)

TEST_F(RawHashSooSamplerTest,
       GtlReclaimExcessCapacityUnsampledSooDoesNotResample) {
  DisableSampling();
  SooInt32Table empty_after_reclaim;
  empty_after_reclaim.insert(1);
  empty_after_reclaim.insert(2);
  empty_after_reclaim.erase(1);
  empty_after_reclaim.erase(2);
  GtlReclaimExcessCapacity(empty_after_reclaim);
  EXPECT_EQ(empty_after_reclaim.capacity(), SooCapacity());
  EXPECT_EQ(HashtablezInfoHandlePeer::GetInfo(empty_after_reclaim), nullptr);

  SooInt32Table full_after_reclaim;
  full_after_reclaim.reserve(100);
  full_after_reclaim.insert(1);
  GtlReclaimExcessCapacity(full_after_reclaim);
  EXPECT_EQ(full_after_reclaim.capacity(), SooCapacity());
  full_after_reclaim.erase(1);

  SampleEveryTable sample_all;
  empty_after_reclaim.insert(1);
  EXPECT_EQ(empty_after_reclaim.capacity(), SooCapacity());
  EXPECT_EQ(HashtablezInfoHandlePeer::GetInfo(empty_after_reclaim), nullptr);

  full_after_reclaim.insert(2);
  EXPECT_EQ(full_after_reclaim.capacity(), SooCapacity());
  EXPECT_EQ(HashtablezInfoHandlePeer::GetInfo(full_after_reclaim), nullptr);
}

TEST(RawHashSamplerTest, SooTableRepeatedInsertEraseReclaimDoesNotResample) {
  if (SooInt32Table().capacity() != SooCapacity()) {
    CHECK_LT(sizeof(void*), 8) << "missing SOO coverage";
    GTEST_SKIP() << "not SOO on this platform";
  }
  std::vector<const HashtablezInfo*> infos =
      SampleSooMutation([](SooInt32Table& t) {
        for (int i = 0; i < 10; ++i) {
          t.insert(1);
          t.erase(1);
          GtlReclaimExcessCapacity(t);
        }
      });
  for (const HashtablezInfo* info : infos) {
    EXPECT_EQ(info->capacity.load(std::memory_order_relaxed), SooCapacity());
    EXPECT_EQ(info->size.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(info->num_compactions.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(info->bytes_reclaimed.load(std::memory_order_relaxed), 0);
  }
}

#endif  // ABSL_INTERNAL_HASHTABLEZ_SAMPLE

TEST(Table, ReservedNonPowerOfTwoCapacityAndGrowth) {
  // Reserve above kNonPowerOfTwoReserveThreshold (63) should allow
  // non-power-of-two capacity (`16 * m - 1`) smaller than the next power of 2.
  // Use a custom allocator so capacity-formula expectations are independent of
  // TCMalloc size-class upgrades.
  CustomAllocIntTable t;
  t.reserve(120);
  const size_t cap = t.capacity();
  EXPECT_EQ(cap, ReservedSizeToCapacity(120));
  EXPECT_LT(cap, SizeToCapacity(120));
  EXPECT_NE(cap & (cap + 1), 0u);

  // Inserting up to the growth limit should not reallocate.
  const size_t growth_limit = CapacityToGrowth(cap);
  for (size_t i = 0; i < growth_limit; ++i) {
    t.insert(static_cast<int64_t>(i));
  }
  EXPECT_EQ(t.capacity(), cap);
  EXPECT_EQ(t.size(), growth_limit);

  // Growing an already-non-power-of-two table grows by ~1.5x rather than 2x.
  t.insert(static_cast<int64_t>(growth_limit));
  const size_t grown_cap = t.capacity();
  EXPECT_TRUE(IsValidCapacity(grown_cap));
  EXPECT_GT(grown_cap, cap);
  EXPECT_LT(grown_cap, NextCapacity(cap));
  EXPECT_EQ(t.size(), growth_limit + 1);

  // `rehash(0)` shrinks to `ReservedSizeToCapacity(size)` and `rehash(n)` uses
  // `NormalizeReservedCapacity(n)`.
  t.rehash(0);
  EXPECT_EQ(t.capacity(), ReservedSizeToCapacity(t.size()));
  EXPECT_LT(t.capacity(), grown_cap);
  t.rehash(300);
  EXPECT_EQ(t.capacity(), NormalizeReservedCapacity(300));
  for (size_t i = 0; i <= growth_limit; ++i) {
    EXPECT_TRUE(t.contains(static_cast<int64_t>(i)));
  }

  // Growing a non-power-of-two table close to a power of two still grows by
  // ~1.5x past `NormalizeCapacity(old_capacity)` instead of stalling there.
  CustomAllocIntTable near_pow2;
  near_pow2.rehash(239);
  ASSERT_EQ(near_pow2.capacity(), 239u);
  const size_t cap239_limit = CapacityToGrowth(239);
  for (size_t i = 0; i < cap239_limit; ++i) {
    near_pow2.insert(static_cast<int64_t>(i));
  }
  EXPECT_EQ(near_pow2.capacity(), 239u);
  near_pow2.insert(static_cast<int64_t>(cap239_limit));
  EXPECT_EQ(near_pow2.capacity(), RoundUpToValidCapacity(239 + 239 / 2));
  EXPECT_EQ(near_pow2.size(), cap239_limit + 1);
  for (size_t i = 0; i <= cap239_limit; ++i) {
    EXPECT_TRUE(near_pow2.contains(static_cast<int64_t>(i)));
  }
}

TEST(Table, NonPowerOfTwoCollisionAndTombstoneProbing) {
  for (size_t reserve_n : {size_t{70}, size_t{85}, size_t{120}, size_t{180}}) {
    BadTable t;
    t.reserve(reserve_n);
    const size_t cap = t.capacity();
    ASSERT_TRUE(IsValidCapacity(cap));
    const size_t limit = CapacityToGrowth(cap);
    for (size_t i = 0; i < limit; ++i) {
      ASSERT_TRUE(t.insert(static_cast<int64_t>(i)).second);
    }
    EXPECT_EQ(t.capacity(), cap);
    // Erase half and re-insert different keys to stress tombstones + wraparound
    // in triangular-then-reverse-linear probing.
    for (size_t i = 0; i < limit; i += 2) {
      ASSERT_EQ(t.erase(static_cast<int64_t>(i)), 1u);
    }
    for (size_t i = 0; i < limit; i += 2) {
      ASSERT_TRUE(t.insert(static_cast<int64_t>(100000 + i)).second);
    }
    for (size_t i = 0; i < limit; ++i) {
      int64_t expected = (i % 2 == 0) ? static_cast<int64_t>(100000 + i)
                                      : static_cast<int64_t>(i);
      EXPECT_TRUE(t.contains(expected));
      EXPECT_FALSE(t.contains(static_cast<int64_t>(200000 + i)));
    }
  }
}

TEST(Table, ReservedCapacitySweepAndGrowth) {
  auto check_table = [](auto table, size_t reserve_n, auto insert_key) {
    table.reserve(reserve_n);
    const size_t cap = table.capacity();
    ASSERT_TRUE(IsValidCapacity(cap));
    ASSERT_GE(cap, ReservedSizeToCapacity(reserve_n));
    const size_t limit = CapacityToGrowth(cap);
    for (size_t i = 0; i < limit; ++i) {
      ASSERT_TRUE(insert_key(table, static_cast<int64_t>(i)));
    }
    EXPECT_EQ(table.capacity(), cap);
    ASSERT_TRUE(insert_key(table, static_cast<int64_t>(limit)));
    EXPECT_GT(table.capacity(), cap);
    EXPECT_TRUE(IsValidCapacity(table.capacity()));
    for (size_t i = 0; i <= limit; ++i) {
      ASSERT_TRUE(table.contains(static_cast<int64_t>(i)));
    }
    table.rehash(0);
    EXPECT_TRUE(IsValidCapacity(table.capacity()));
    EXPECT_EQ(table.size(), limit + 1);
  };

  for (size_t reserve_n : {70u, 95u, 120u, 200u, 350u, 600u, 1000u}) {
    check_table(absl::flat_hash_set<int64_t>{}, reserve_n,
                [](auto& t, int64_t k) { return t.insert(k).second; });
    check_table(absl::flat_hash_map<int64_t, std::array<int64_t, 7>>{},
                reserve_n, [](auto& t, int64_t k) {
                  return t.emplace(k, std::array<int64_t, 7>{}).second;
                });
  }
}

}  // namespace
}  // namespace container_internal
ABSL_NAMESPACE_END
}  // namespace absl

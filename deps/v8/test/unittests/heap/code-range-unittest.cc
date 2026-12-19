// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/code-range.h"

#include "src/base/bounded-page-allocator.h"
#include "src/codegen/assembler-inl.h"
#include "src/codegen/reloc-info.h"
#include "src/flags/flags.h"
#include "src/heap/normal-page.h"
#include "src/snapshot/embedded/embedded-data-inl.h"
#include "src/utils/allocation.h"
#include "test/common/flag-utils.h"
#include "test/unittests/test-utils.h"

namespace v8::internal {

using RedZoneTest = TestWithIsolate;

constexpr size_t kPageSize = NormalPage::kPageSize;
constexpr size_t kNumPagesInReservation = 10;
constexpr size_t kReservationSize = kNumPagesInReservation * kPageSize;

Address AllocatePage(v8::PageAllocator& allocator) {
  return reinterpret_cast<Address>(allocator.AllocatePages(
      nullptr, kPageSize, kPageSize, PageAllocator::Permission::kNoAccess));
}

bool FreePage(v8::PageAllocator& allocator, Address page) {
  return allocator.FreePages(reinterpret_cast<void*>(page), kPageSize);
}

std::pair<VirtualMemory, std::unique_ptr<base::BoundedPageAllocator>>
InitializeReservationAndAllocator() {
  v8::PageAllocator* platform_allocator =
      v8::internal::GetPlatformPageAllocator();
  VirtualMemory reservation(platform_allocator, kReservationSize,
                            v8::PageAllocator::AllocationHint(), kPageSize,
                            PageAllocator::Permission::kReadWrite);
  std::unique_ptr<base::BoundedPageAllocator> bpa =
      std::make_unique<base::BoundedPageAllocator>(
          platform_allocator, reservation.address(), kReservationSize,
          kPageSize, base::PageInitializationMode::kRecommitOnly,
          base::PageFreeingMode::kDiscard);
  return std::make_pair(std::move(reservation), std::move(bpa));
}

TEST_F(RedZoneTest, Uninitialized) {
  RedZones red_zones;
  EXPECT_FALSE(red_zones.TryAdd(base::AddressRegion(kNullAddress, 0)));
  EXPECT_FALSE(red_zones.TryRemove(base::AddressRegion(kNullAddress, 0)));
}

TEST_F(RedZoneTest, AddWholeReservationAsRedZone) {
  auto [reservation, allocator] = InitializeReservationAndAllocator();

  RedZones red_zones;
  red_zones.Initialize(allocator.get());

  // Nothing added to the red zone yet, so we should be able to allocate memory.
  Address page = AllocatePage(*allocator);
  EXPECT_NE(kNullAddress, page);
  // Free the memory to return into initial state.
  EXPECT_TRUE(FreePage(*allocator, page));

  // Add the whole region as red zone.
  EXPECT_TRUE(red_zones.TryAdd(
      base::AddressRegion(allocator->begin(), allocator->size())));
  // Allocation should not return anything anymore.
  EXPECT_EQ(kNullAddress, AllocatePage(*allocator));
  red_zones.Reset();
  // Even after resetting the red zones we won't be able to reuse the red zone
  // space.
  EXPECT_EQ(kNullAddress, AllocatePage(*allocator));
}

TEST_F(RedZoneTest, SplitOnce) {
  auto [reservation, allocator] = InitializeReservationAndAllocator();

  RedZones red_zones;
  red_zones.Initialize(allocator.get());

  // Add the whole region as red zone.
  EXPECT_TRUE(red_zones.TryAdd(
      base::AddressRegion(allocator->begin(), allocator->size())));
  // Allocation should not return anything anymore.
  EXPECT_EQ(kNullAddress, AllocatePage(*allocator));
  // We split the red zone and remove the 2nd page.
  EXPECT_TRUE(red_zones.TryRemove(
      base::AddressRegion(allocator->begin() + kPageSize, kPageSize)));
  // Subsequent allocation should return the 2nd page.
  EXPECT_EQ(allocator->begin() + kPageSize, AllocatePage(*allocator));
  // Subsequent allocation should not find anything anymore.
  EXPECT_EQ(kNullAddress, AllocatePage(*allocator));
}

TEST_F(RedZoneTest, SplitAll) {
  auto [reservation, allocator] = InitializeReservationAndAllocator();

  RedZones red_zones;
  red_zones.Initialize(allocator.get());

  // Add the whole region as red zone.
  EXPECT_TRUE(red_zones.TryAdd(
      base::AddressRegion(allocator->begin(), allocator->size())));
  // Allocation should not return anything anymore.
  EXPECT_EQ(kNullAddress, AllocatePage(*allocator));
  for (size_t i = 0; i < kNumPagesInReservation; i++) {
    EXPECT_TRUE(red_zones.TryRemove(
        base::AddressRegion(allocator->begin() + kPageSize * i, kPageSize)));
  }
  // Whole reservation should be usable again.
  for (size_t i = 0; i < kNumPagesInReservation; i++) {
    EXPECT_NE(kNullAddress, AllocatePage(*allocator));
  }
}

using CodeRangeTest = TestWithIsolate;

TEST_F(CodeRangeTest, ImmutableCodeRangeRemapAndFree) {
  // In production, RemapEmbeddedBuiltins is only called from
  // Isolate::MaybeRemapEmbeddedBuiltinsIntoCodeRange, which returns early
  // unless is_short_builtin_calls_enabled() && RequiresCodeRange(). Gate
  // this test the same way so it only exercises the function on
  // configurations where production does.
  if (!i_isolate()->is_short_builtin_calls_enabled() ||
      !i_isolate()->RequiresCodeRange())
    return;

  CodeRange code_range;
  ASSERT_TRUE(code_range.InitReservation(GetPlatformPageAllocator(),
                                         kMinimumCodeRangeSize,
                                         /*immutable=*/true));
  ASSERT_NE(nullptr, i_isolate()->embedded_blob_code());
  uint8_t* copy = code_range.RemapEmbeddedBuiltins(
      i_isolate(), i_isolate()->embedded_blob_code(),
      i_isolate()->embedded_blob_code_size());
  ASSERT_NE(nullptr, copy);
  if (!(V8_ENABLE_BUILTINS_RESHUFFLING_BOOL &&
        v8_flags.random_reshuffle_builtins)) {
    EXPECT_EQ(0, memcmp(copy, i_isolate()->embedded_blob_code(),
                        i_isolate()->embedded_blob_code_size()));
  }
  code_range.Free();
}

#ifdef V8_ENABLE_BUILTINS_RESHUFFLING
TEST_F(CodeRangeTest, RandomReshuffleRemappedBuiltins) {
  {
    FlagScope<bool> text_readable_flag(&v8_flags.text_is_readable, false);
    FlagScope<bool> partial_cp_flag(&v8_flags.partial_constant_pool,
                                    v8_flags.partial_constant_pool);
    FlagScope<bool> reshuffle_flag(&v8_flags.random_reshuffle_builtins, true);
    FlagList::EnforceFlagImplications();
    EXPECT_FALSE(v8_flags.random_reshuffle_builtins);
  }

  if (!i_isolate()->is_short_builtin_calls_enabled() ||
      !i_isolate()->RequiresCodeRange() || !v8_flags.text_is_readable) {
    return;
  }
  ASSERT_NE(nullptr, i_isolate()->embedded_blob_code());

  FlagScope<bool> reshuffle_flag(&v8_flags.random_reshuffle_builtins, true);
  FlagScope<unsigned int> seed_flag(&v8_flags.random_reshuffle_builtins_seed,
                                    12345u);

  EmbeddedData global_blob = EmbeddedData::FromBlob();
  EmbeddedData src_blob = EmbeddedData::FromBlob(i_isolate());

  CodeRange code_range1;
  ASSERT_TRUE(code_range1.InitReservation(GetPlatformPageAllocator(),
                                          kMinimumCodeRangeSize,
                                          /*immutable=*/false));
  uint8_t* copy1 = code_range1.RemapEmbeddedBuiltins(
      i_isolate(), i_isolate()->embedded_blob_code(),
      i_isolate()->embedded_blob_code_size());
  ASSERT_NE(nullptr, copy1);
  ASSERT_NE(nullptr, code_range1.embedded_blob_data_copy());

  EmbeddedData dst_blob1 = EmbeddedData::FromBlob(&code_range1);

  bool order_changed = false;
  for (ReorderedBuiltinIndex i = 0; i < Builtins::kBuiltinCount; i++) {
    if (dst_blob1.GetBuiltinId(i) != global_blob.GetBuiltinId(i)) {
      order_changed = true;
      break;
    }
  }
  EXPECT_TRUE(order_changed);

  static constexpr int kRelocMask =
      RelocInfo::ModeMask(RelocInfo::CODE_TARGET) |
      RelocInfo::ModeMask(RelocInfo::RELATIVE_CODE_TARGET);
  for (Builtin b = Builtins::kFirst; b <= Builtins::kLast; ++b) {
    EXPECT_EQ(src_blob.InstructionSizeOf(b), dst_blob1.InstructionSizeOf(b));
    EXPECT_EQ(b, dst_blob1.TryLookupCode(dst_blob1.InstructionStartOf(b)));
    EXPECT_EQ(b, dst_blob1.TryLookupCode(dst_blob1.InstructionEndOf(b) - 1));

    if (src_blob.RelocInfoSizeOf(b) > 0) {
      RelocIterator src_it(&src_blob, b, kRelocMask);
      RelocIterator dst_it(&dst_blob1, b, kRelocMask);
      while (!src_it.done()) {
        ASSERT_FALSE(dst_it.done());
        Builtin target =
            src_blob.TryLookupCode(src_it.rinfo()->target_address());
        ASSERT_TRUE(Builtins::IsBuiltinId(target));
        EXPECT_EQ(dst_blob1.InstructionStartOf(target),
                  dst_it.rinfo()->target_address());
        src_it.next();
        dst_it.next();
      }
      EXPECT_TRUE(dst_it.done());
    }
  }

  // Same seed produces the exact same builtin order.
  CodeRange code_range2;
  ASSERT_TRUE(code_range2.InitReservation(GetPlatformPageAllocator(),
                                          kMinimumCodeRangeSize,
                                          /*immutable=*/false));
  code_range2.RemapEmbeddedBuiltins(i_isolate(),
                                    i_isolate()->embedded_blob_code(),
                                    i_isolate()->embedded_blob_code_size());
  EmbeddedData dst_blob2 = EmbeddedData::FromBlob(&code_range2);
  for (ReorderedBuiltinIndex i = 0; i < Builtins::kBuiltinCount; i++) {
    EXPECT_EQ(dst_blob1.GetBuiltinId(i), dst_blob2.GetBuiltinId(i));
  }

  // Different seed produces a different builtin order.
  v8_flags.random_reshuffle_builtins_seed.Overwrite(67890u);
  CodeRange code_range3;
  ASSERT_TRUE(code_range3.InitReservation(GetPlatformPageAllocator(),
                                          kMinimumCodeRangeSize,
                                          /*immutable=*/false));
  code_range3.RemapEmbeddedBuiltins(i_isolate(),
                                    i_isolate()->embedded_blob_code(),
                                    i_isolate()->embedded_blob_code_size());
  EmbeddedData dst_blob3 = EmbeddedData::FromBlob(&code_range3);
  bool seed_differs = false;
  for (ReorderedBuiltinIndex i = 0; i < Builtins::kBuiltinCount; i++) {
    if (dst_blob1.GetBuiltinId(i) != dst_blob3.GetBuiltinId(i)) {
      seed_differs = true;
      break;
    }
  }
  EXPECT_TRUE(seed_differs);

  // Explicit deterministic order via EmbeddedData::CreateReorderedCopy.
  std::vector<Builtin> reversed_builtins(Builtins::kBuiltinCount);
  for (int i = 0; i < Builtins::kBuiltinCount; i++) {
    reversed_builtins[i] = Builtins::FromInt(Builtins::kBuiltinCount - 1 - i);
  }
  auto manual_code = std::make_unique<uint8_t[]>(src_blob.code_size());
  std::unique_ptr<uint8_t[]> manual_data = src_blob.CreateReorderedCopy(
      manual_code.get(), base::VectorOf(reversed_builtins));
  EmbeddedData manual_blob =
      EmbeddedData::FromBlobForTesting(manual_code.get(), src_blob.code_size(),
                                       manual_data.get(), src_blob.data_size());
  for (ReorderedBuiltinIndex i = 0; i < Builtins::kBuiltinCount; i++) {
    EXPECT_EQ(reversed_builtins[i], manual_blob.GetBuiltinId(i));
  }

  code_range1.Free();
  code_range2.Free();
  code_range3.Free();
}
#else
TEST_F(CodeRangeTest, RandomReshuffleBuiltinsOverriddenWhenDisabled) {
  EXPECT_FALSE(v8_flags.random_reshuffle_builtins);
  {
    FlagScope<bool> reshuffle_flag(&v8_flags.random_reshuffle_builtins, true);
    FlagList::EnforceFlagImplications();
    EXPECT_FALSE(v8_flags.random_reshuffle_builtins);
  }

  if (!i_isolate()->is_short_builtin_calls_enabled() ||
      !i_isolate()->RequiresCodeRange()) {
    return;
  }
  FlagScope<bool> reshuffle_flag(&v8_flags.random_reshuffle_builtins, true);
  CodeRange code_range;
  ASSERT_TRUE(code_range.InitReservation(GetPlatformPageAllocator(),
                                         kMinimumCodeRangeSize,
                                         /*immutable=*/false));
  uint8_t* copy = code_range.RemapEmbeddedBuiltins(
      i_isolate(), i_isolate()->embedded_blob_code(),
      i_isolate()->embedded_blob_code_size());
  ASSERT_NE(nullptr, copy);
  EXPECT_EQ(nullptr, code_range.embedded_blob_data_copy());
  EXPECT_EQ(0, memcmp(copy, i_isolate()->embedded_blob_code(),
                      i_isolate()->embedded_blob_code_size()));
  code_range.Free();
}
#endif  // V8_ENABLE_BUILTINS_RESHUFFLING

}  // namespace v8::internal

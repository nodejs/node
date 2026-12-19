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
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/dynamic_annotations.h"
#include "absl/base/internal/endian.h"
#include "absl/base/internal/raw_logging.h"
#include "absl/base/optimization.h"
#include "absl/container/internal/container_memory.h"
#include "absl/container/internal/hashtable_control_bytes.h"
#include "absl/container/internal/hashtablez_sampler.h"
#include "absl/container/internal/raw_hash_set_resize_impl.h"
#include "absl/functional/function_ref.h"
#include "absl/hash/hash.h"
#include "absl/numeric/bits.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace container_internal {

// Represents a control byte corresponding to a full slot with arbitrary hash.
constexpr ctrl_t ZeroCtrlT() { return static_cast<ctrl_t>(0); }

// A single byte for default-constructed iterators. We leave it uninitialized
// because reading this memory is a bug.
ABSL_DLL char kDefaultIterSlot;

// We need one full byte followed by a sentinel byte for iterator::operator++.
ABSL_CONST_INIT ABSL_DLL const ctrl_t kSooControl[2] = {ZeroCtrlT(),
                                                        ctrl_t::kSentinel};
// We need one full byte followed by a sentinel byte for iterator::operator++.
ABSL_CONST_INIT ABSL_DLL const ctrl_t kInsertIteratorControl[2] = {
    ZeroCtrlT(), ctrl_t::kSentinel};

namespace {

#ifdef ABSL_SWISSTABLE_ASSERT
#error ABSL_SWISSTABLE_ASSERT cannot be directly set
#else
// We use this macro for assertions that users may see when the table is in an
// invalid state that sanitizers may help diagnose.
#define ABSL_SWISSTABLE_ASSERT(CONDITION) \
  assert((CONDITION) && "Try enabling sanitizers.")
#endif

void ValidateMaxSize([[maybe_unused]] size_t size,
                     [[maybe_unused]] size_t key_size,
                     [[maybe_unused]] size_t slot_size) {
  ABSL_SWISSTABLE_ASSERT(size <= MaxValidSize(key_size, slot_size));
}
void ValidateMaxCapacity(size_t capacity, [[maybe_unused]] size_t key_size,
                         [[maybe_unused]] size_t slot_size) {
  if (capacity <= 1) return;
  ABSL_SWISSTABLE_ASSERT(capacity <=
                         SizeToCapacity(MaxValidSize(key_size, slot_size)));
}

// Returns "random" seed.
inline size_t RandomSeed() {
  constexpr size_t kIncrement = 0xad53;
#ifdef ABSL_HAVE_THREAD_LOCAL
  static thread_local size_t counter = 0;
  counter += kIncrement;
  size_t value = counter;
#else   // ABSL_HAVE_THREAD_LOCAL
  static std::atomic<size_t> counter(0);
  size_t value = counter.fetch_add(kIncrement, std::memory_order_relaxed);
#endif  // ABSL_HAVE_THREAD_LOCAL
  // Shift right by 12 so the low bits include page-level ASLR entropy.
  return value ^
         static_cast<size_t>(reinterpret_cast<uintptr_t>(&counter) >> 12);
}

bool ShouldRehashForBugDetection(size_t capacity) {
  // Note: we can't use the abseil-random library because abseil-random
  // depends on swisstable. We want to return true with probability
  // `min(1, RehashProbabilityConstant() / capacity())`. In order to do this,
  // we probe based on a random hash and see if the offset is less than
  // RehashProbabilityConstant().
  return probe(ProbeCapacity(capacity), absl::HashOf(RandomSeed())).offset() <
         RehashProbabilityConstant();
}

// Returns the top bit of H1 (which includes a bit of the per-table seed), used
// by small tables to choose between two positions for a new element.
bool H1TopBit(size_t hash) {
  return (H1(hash) >> (sizeof(size_t) * 8 - 1)) != 0;
}

size_t HashForKey(const CommonFields& common, EncodedHashKey hasher,
                  HashForKeyFn get_hash) {
  return get_hash(hasher, 0) ^ common.seed().seed();
}

// Returns the offset of the new element after resize from capacity 1 to 3.
size_t Resize1To3NewOffset(size_t hash) {
  // After resize from capacity 1 to 3, we always have exactly the slot with
  // index 1 occupied, so we need to insert either at index 0 or index 2.
  static_assert(SooSlotIndex() == 1);
  return H1TopBit(hash) ? 2 : 0;
}

// Returns the address of the ith slot in slots where each slot occupies
// slot_size.
inline void* SlotAddress(void* slot_array, size_t slot, size_t slot_size) {
  return static_cast<void*>(static_cast<char*>(slot_array) +
                            (slot * slot_size));
}

// Returns the address of the slot `i` iterations after `slot` assuming each
// slot has the specified size.
inline void* NextSlot(void* slot, size_t slot_size, size_t i = 1) {
  return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(slot) +
                                 slot_size * i);
}

// Returns the address of the slot just before `slot` assuming each slot has the
// specified size.
inline void* PrevSlot(void* slot, size_t slot_size) {
  return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(slot) - slot_size);
}

}  // namespace

// Must be defined out-of-line to avoid MSVC error C2482 on some platforms,
// which is caused by non-constexpr initialization.
uint8_t NextHashTableSeed() {
  return static_cast<uint8_t>(RandomSeed());
}

GenerationType* EmptyGeneration() {
  if (SwisstableGenerationsEnabled()) {
    constexpr size_t kNumEmptyGenerations = 1024;
    static constexpr GenerationType kEmptyGenerations[kNumEmptyGenerations]{};
    return const_cast<GenerationType*>(
        &kEmptyGenerations[RandomSeed() % kNumEmptyGenerations]);
  }
  return nullptr;
}

size_t TestOnlyH2Mask() { return size_t{0x7f}; }

size_t TestOnlyIgnoredBitsMask() {
  // H2 uses the low 7 bits and H1 uses the high bits (via MultiplyHigh). On
  // 64-bit, we ignore bits 7..25 because max table capacity fits in 38 bits
  // (kNumPositionsShift == 26). We use all the hash bits in 32-bit mode so the
  // mask is 0 in that case.
  if constexpr (sizeof(size_t) == 8) {
    return ((size_t{1} << 26) - 1) & ~TestOnlyH2Mask();
  }
  return 0;
}

size_t TestOnlyStuckBits(const HashtablezInfo& info) {
  return (info.hashes_bitwise_and.load(std::memory_order_relaxed) |
          ~info.hashes_bitwise_or.load(std::memory_order_relaxed)) &
         ~TestOnlyIgnoredBitsMask();
}

bool CommonFieldsGenerationInfoEnabled::
    should_rehash_for_bug_detection_on_insert(size_t capacity) const {
  if (reserved_growth_ == kReservedGrowthJustRanOut) return true;
  if (reserved_growth_ > 0) return false;
  return ShouldRehashForBugDetection(capacity);
}

namespace {

// Probes an array of control bits using a probe sequence,
// and returns the mask corresponding to the first group with a deleted or empty
// slot.
inline Group::NonIterableBitMaskType probe_till_first_non_full_group(
    const ctrl_t* ctrl, probe_seq<Group::kWidth>& seq,
    [[maybe_unused]] size_t capacity) {
  while (true) {
    GroupFullEmptyOrDeleted g{ctrl + seq.offset()};
    auto mask = g.MaskEmptyOrDeleted();
    if (mask) {
      return mask;
    }
    seq.next();
  }
}

FindInfo find_first_non_full_from_offset(size_t cap, const ctrl_t* ctrl,
                                         size_t offset) {
  auto seq = probe_from_offset(ProbeCapacity(cap), offset);
  if (IsEmptyOrDeleted(ctrl[seq.offset()])) {
    return {seq.offset(), /*probe_length=*/0};
  }
  auto mask = probe_till_first_non_full_group(ctrl, seq, cap);
  return {seq.offset(mask.LowestBitSet()), seq.index()};
}

// Cold fallback after the initial group at `offset` was found full.
ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE FindInfo
find_first_non_full_after_first_group(ProbeCapacity probe_capacity,
                                      const ctrl_t* ctrl, size_t offset) {
  auto seq = probe_from_offset(probe_capacity, offset);
  seq.next();
  auto mask =
      probe_till_first_non_full_group(ctrl, seq, probe_capacity.capacity());
  return {seq.offset(mask.LowestBitSet()), seq.index()};
}

// Probes an array of control bits using a probe sequence derived from `hash`,
// and returns the offset corresponding to the first deleted or empty slot.
//
// Behavior when the entire table is full is undefined.
//
// NOTE: this function must work with tables having both empty and deleted
// slots in the same group. Such tables appear during `erase()`.
FindInfo find_first_non_full(size_t cap, const ctrl_t* ctrl, size_t hash) {
  return find_first_non_full_from_offset(
      cap, ctrl, ProbeCapacity(cap).H1ToOffset(H1(hash)));
}

// Same as `find_first_non_full`, but returns the mask corresponding to the
// first group with a deleted or empty slot.
std::pair<FindInfo, Group::NonIterableBitMaskType> find_first_non_full_group(
    const CommonFields& common, size_t hash) {
  auto seq = probe(common, hash);
  auto mask =
      probe_till_first_non_full_group(common.control(), seq, common.capacity());
  return {{seq.offset(), seq.index()}, mask};
}

template <class Fn>
void IterateOverFullSlotsImpl(const ctrl_t* ctrl, void* slot, size_t remaining,
                              size_t slot_size, Fn cb) {
  if (remaining == 0) return;
  // MaskFull visits occupied positions in ascending order, so for half-group
  // tables the remaining counter reaches zero before reaching the sentinel or
  // any cloned control bytes.
  while (true) {
    for (uint32_t i : GroupFullEmptyOrDeleted(ctrl).MaskFull()) {
      ABSL_SWISSTABLE_ASSERT(IsFull(ctrl[i]) &&
                             "hash table was modified unexpectedly");
      cb(ctrl + i, SlotAddress(slot, i, slot_size));
      if (--remaining == 0) return;
    }
    ctrl += Group::kWidth;
    slot = NextSlot(slot, slot_size, Group::kWidth);
    ABSL_SWISSTABLE_ASSERT(*(ctrl - 1) != ctrl_t::kSentinel &&
                           "hash table was modified unexpectedly");
  }
}

template <class Fn>
void IterateOverFullSlotsImpl(const CommonFields& c, size_t slot_size, Fn cb) {
  const size_t cap = c.capacity();
  ABSL_ASSUME(cap > kMaxSmallCapacity);
  const size_t original_size = c.size();
  IterateOverFullSlotsImpl(c.control(), c.slot_array(cap), original_size,
                           slot_size, cb);
  // Erasure of the current element is allowed in the callback for
  // absl::erase_if, so the final size may be smaller than the initial size.
  ABSL_SWISSTABLE_ASSERT(original_size >= c.size() &&
                         "hash table was modified unexpectedly");
}

}  // namespace

#ifndef NDEBUG
ReentranceGuard::ReentranceGuard(CommonFields& common)
    : common_(common), capacity_(common.maybe_invalid_capacity()) {
  common_.set_capacity(HashtableCapacity::CreateReentrance());
}

ReentranceGuard::~ReentranceGuard() { common_.set_capacity(capacity_); }
#endif  // NDEBUG

void CommonFields::AssertInSooModeImpl() const {
  ABSL_SWISSTABLE_ASSERT(capacity() == SooCapacity());
  ABSL_SWISSTABLE_ASSERT(!has_infoz());
}

void CommonFields::AssertNotDebugCapacityImpl() const {
  const HashtableCapacity cap = maybe_invalid_capacity();
  assert(!cap.IsReentrance() &&
         "Reentrant container access during element construction/destruction "
         "is not allowed.");
  if (cap.IsDestroyed()) {
    ABSL_RAW_LOG(FATAL, "Use of destroyed hash table.");
  }
  if (SwisstableGenerationsEnabled() && ABSL_PREDICT_FALSE(cap.IsMovedFrom())) {
    if (cap.IsSelfMovedFrom()) {
      // If this log triggers, then a hash table was move-assigned to itself
      // and then used again later without being reinitialized.
      ABSL_RAW_LOG(FATAL, "Use of self-move-assigned hash table.");
    }
    ABSL_RAW_LOG(FATAL, "Use of moved-from hash table.");
  }
}

void CommonFields::annotate_for_bug_detection_on_move(
    CommonFields& that, const PolicyFunctions& policy) {
  ABSL_SWISSTABLE_ASSERT(SwisstableGenerationsEnabled());
  that.set_capacity(this == &that ? HashtableCapacity::CreateSelfMovedFrom()
                                  : HashtableCapacity::CreateMovedFrom());
  if (!maybe_invalid_capacity().IsValid() ||
      capacity() == policy.alloc_policy->soo_capacity()) {
    return;
  }
  increment_generation();
  if (!empty() && ShouldRehashForBugDetection(capacity())) {
    ResizeAllocatedTableWithSeedChange(*this, policy, capacity());
  }
}

void ConvertDeletedToEmptyAndFullToDeleted(ctrl_t* ctrl, size_t capacity) {
  ABSL_SWISSTABLE_ASSERT(ctrl[capacity] == ctrl_t::kSentinel);
  ABSL_SWISSTABLE_ASSERT(IsValidCapacity(capacity));
  for (ctrl_t* pos = ctrl; pos < ctrl + capacity; pos += Group::kWidth) {
    Group{pos}.ConvertSpecialToEmptyAndFullToDeleted(pos);
  }
  // Copy the cloned ctrl bytes.
  std::memcpy(ctrl + capacity + 1, ctrl, NumClonedBytes());
  ctrl[capacity] = ctrl_t::kSentinel;
}

void IterateOverFullSlots(const CommonFields& c, size_t slot_size,
                          absl::FunctionRef<void(const ctrl_t*, void*)> cb) {
  IterateOverFullSlotsImpl(c, slot_size, cb);
}

void CommonFields::InitGrowthLeftNoDeleted(size_t growth_left,
                                           size_t capacity) {
  if (capacity <= GrowthInfoLowerBound::kMaxGrowthLeftLowerBound) {
    inline_data_.set_growth_info_lower_bound(
        GrowthInfoLowerBound(static_cast<uint8_t>(growth_left)));
  } else {
    const size_t overflow =
        growth_left > GrowthInfoLowerBound::kMaxGrowthLeftLowerBound
            ? (growth_left >> kGrowthLeftOverflowShift) - 1
            : 0;
    const size_t lower_bound =
        growth_left - (overflow << kGrowthLeftOverflowShift);
    inline_data_.set_growth_info_lower_bound(
        GrowthInfoLowerBound(static_cast<uint8_t>(lower_bound)));
    SetGrowthInfoOverflow(overflow);
  }
}

size_t CommonFields::GetGrowthLeftTotalSlow(size_t capacity) const {
  size_t result = inline_data_.growth_info_lower_bound().GetGrowthLeft();
  if (capacity > GrowthInfoLowerBound::kMaxGrowthLeftLowerBound) {
    result += GetOverflowGrowthLeft() << kGrowthLeftOverflowShift;
  }
  return result;
}

void CommonFields::OverwriteFullAsEmpty() {
  if (inline_data_.growth_info_lower_bound().GetGrowthLeft() <
      GrowthInfoLowerBound::kMaxGrowthLeftLowerBound) {
    inline_data_.overwrite_full_as_empty_in_lower_bound();
  } else {
    // Carry one overflow unit (64) to growth_left_overflow and reset
    // lower_bound from 127 to 64 so subsequent erases stay inline.
    inline_data_.decrement_growth_info_lower_bound(kGrowthLeftOverflowUnit - 1);
    SetGrowthInfoOverflow(GetOverflowGrowthLeft() + 1);
  }
}

GrowthInfoLowerBound CommonFields::RebalanceGrowthLeftLowerBound(
    size_t capacity) {
  auto growth_left_lower_bound = GetGrowthInfoLowerBound();
  if (capacity <= GrowthInfoLowerBound::kMaxGrowthLeftLowerBound ||
      // For tables with deleted slots, we often call rebalance even if
      // we have growth left in the lower bound.
      growth_left_lower_bound.HasDeletedAndGrowthLeft()) {
    return growth_left_lower_bound;
  } else {
    return RebalanceGrowthLeftLowerBoundLargeCapacity();
  }
}

ABSL_ATTRIBUTE_NOINLINE GrowthInfoLowerBound
CommonFields::RebalanceGrowthLeftLowerBoundLargeCapacity() {
  const size_t overflow_growth_left = GetOverflowGrowthLeft();
  const size_t lower_bound_growth_left = GetGrowthLeftLowerBound();
  if (overflow_growth_left > 0 &&
      lower_bound_growth_left <=
          GrowthInfoLowerBound::kMaxGrowthLeftLowerBound -
              kGrowthLeftOverflowUnit) {
    SetGrowthInfoOverflow(overflow_growth_left - 1);
    inline_data_.increment_growth_info_lower_bound(kGrowthLeftOverflowUnit);
  }
  auto result = GetGrowthInfoLowerBound();
  ABSL_SWISSTABLE_ASSERT(
      (result.GetGrowthLeft() > 0 ||
       (GetGrowthLeftLowerBound() == 0 && GetOverflowGrowthLeft() == 0)) &&
      "rebalance may return 0 only if we have absolutely no growth left");
  return result;
}

HashtablezInfoHandle CommonFields::infoz_from_control(ctrl_t* ctrl) const {
  // growth_info is stored before control bytes.
  ABSL_SWISSTABLE_ASSERT(has_infoz());
  HashtablezInfoHandle res;
  void* src = reinterpret_cast<char*>(ctrl) -
              MetadataBeforeControlSize(/*has_infoz=*/true, capacity());
  std::memcpy(&res, src, sizeof(HashtablezInfoHandle));
  return res;
}

HashtablezInfoHandle CommonFields::infoz_ptr() const {
  return infoz_from_control(control());
}

void CommonFields::set_infoz(HashtablezInfoHandle infoz) {
  ABSL_SWISSTABLE_ASSERT(has_infoz());
  void* dst = reinterpret_cast<char*>(control()) -
              MetadataBeforeControlSize(/*has_infoz=*/true, capacity());
  std::memcpy(dst, &infoz, sizeof(HashtablezInfoHandle));
}

// Leading parameters match `operator new(size_t)` and
// `operator delete(void*, size_t)` so callers set up those argument registers
// once before branching on `is_custom_alloc`.
//
// The prototypes below only exist to silence -Wmissing-prototypes.
// We define these functions with external linkage so compiler does not split
// `policy` into scalar arguments at every caller.
void* CustomAllocate(size_t alloc_size, const AllocPolicy& __restrict policy,
                     CommonFields& common);
void CustomDeallocate(void* backing_array, size_t alloc_size,
                      const AllocPolicy& __restrict policy,
                      CommonFields& common);

ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void* CustomAllocate(
    size_t alloc_size, const AllocPolicy& __restrict policy,
    CommonFields& common) {
  ABSL_SWISSTABLE_ASSERT(policy.is_custom_alloc);
  const auto& custom = static_cast<const CustomAllocPolicy&>(policy);
  return custom.alloc(custom.get_char_alloc(common), alloc_size);
}

ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void CustomDeallocate(
    void* backing_array, size_t alloc_size,
    const AllocPolicy& __restrict policy, CommonFields& common) {
  ABSL_SWISSTABLE_ASSERT(policy.is_custom_alloc);
  const auto& custom = static_cast<const CustomAllocPolicy&>(policy);
  custom.dealloc(custom.get_char_alloc(common), backing_array, alloc_size);
}

namespace {

void DeallocBackingArrayImpl(CommonFields& c,
                             const AllocPolicy& __restrict policy,
                             size_t capacity, ctrl_t* ctrl, size_t slot_size,
                             bool has_infoz, size_t blocked_element_count) {
  RawHashSetLayout layout(capacity, slot_size, policy.slot_align_mask,
                          has_infoz, blocked_element_count);
  void* backing_array = ctrl - layout.control_offset();
  const size_t alloc_size = layout.alloc_size();
  // Unpoison before returning the memory to the allocator.
  SanitizerUnpoisonMemoryRegion(backing_array, alloc_size);
  if (ABSL_PREDICT_TRUE(!policy.is_custom_alloc)) {
    DeallocateBackingArray<kStandardBackingArrayAlignment,
                           std::allocator<char>>(&c, backing_array, alloc_size);
  } else {
    CustomDeallocate(backing_array, alloc_size, policy, c);
  }
}

void DeallocBackingArrayImpl(CommonFields& c,
                             const AllocPolicy& __restrict policy) {
  DeallocBackingArrayImpl(c, policy, c.capacity(), c.control(),
                          policy.slot_size, c.has_infoz(),
                          c.blocked_element_count());
}

}  // namespace

void UnregisterAndDeallocBackingArray(CommonFields& c,
                                      const DtorPolicy& __restrict policy,
                                      DeallocBackingArrayFn dealloc,
                                      void* alloc) {
  c.infoz().Unregister();
  // Read `c.capacity()` after `Unregister()` so `inline_data_` does not need
  // to be spilled across the cold `UnsampleSlow` call (it is reloaded afterward
  // for `has_infoz()` and `blocked_element_count()` anyway).
  RawHashSetLayout layout(c.capacity(), policy.slot_size,
                          policy.slot_align_mask, c.has_infoz(),
                          c.blocked_element_count());
  void* backing_array = c.control() - layout.control_offset();
  // Unpoison before returning the memory to the allocator.
  SanitizerUnpoisonMemoryRegion(backing_array, layout.alloc_size());
  dealloc(alloc, backing_array, layout.alloc_size());
}

namespace {

void ResetGrowthLeft(size_t capacity, size_t occupied_elements,
                     CommonFields& common) {
  common.InitGrowthLeftNoDeleted(CapacityToGrowth(capacity) - occupied_elements,
                                 capacity);
}

// Finds guaranteed to exists empty slot from the given position.
// NOTE: this function is almost never triggered inside of the
// DropDeletesWithoutResize, so we keep it simple.
// The table is rather sparse, so empty slot will be found very quickly.
size_t FindEmptySlot(size_t start, size_t end, const ctrl_t* ctrl) {
  for (size_t i = start; i < end; ++i) {
    if (IsEmpty(ctrl[i])) {
      return i;
    }
  }
  ABSL_UNREACHABLE();
}

// Finds guaranteed to exist full slot starting from the given position.
// NOTE: this function is only triggered for rehash(0), when we need to
// go back to SOO state, so we keep it simple.
size_t FindFirstFullSlot(size_t start, size_t end, const ctrl_t* ctrl) {
  for (size_t i = start; i < end; ++i) {
    if (IsFull(ctrl[i])) {
      return i;
    }
  }
  ABSL_UNREACHABLE();
}

// Sets sanitizer poisoning for slot corresponding to control byte being set.
inline void DoSanitizeOnSetCtrl(size_t cap, ctrl_t* ctrl, size_t i, ctrl_t h,
                                size_t slot_size) {
  ABSL_ASSUME(cap > kMaxSmallCapacity);
  ABSL_SWISSTABLE_ASSERT(i < cap);
  void* slot_i =
      SlotAddress(ctrl + NumControlBytesForLargeTable(cap), i, slot_size);
  if (IsFull(h)) {
    SanitizerUnpoisonMemoryRegion(slot_i, slot_size);
  } else {
    SanitizerPoisonMemoryRegion(slot_i, slot_size);
  }
}

// Sets `ctrl[i]` to `h`.
//
// Unlike setting it directly, this function will perform bounds checks and
// mirror the value to the cloned tail if necessary.
inline void SetCtrlNoSanitizeImpl(size_t cap, ctrl_t* ctrl, size_t i,
                                  ctrl_t h) {
  ABSL_SWISSTABLE_ASSERT(i < cap);
  // Select the base pointer rather than the index so `ctrl + cap + 1` does not
  // depend on `i`. When inlined, it can reuse `ctrl + cap` from `slot_array`
  // and be hoisted out of loops.
  ctrl_t* cloned_ctrl_base = i < NumClonedBytes() ? ctrl + cap + 1 : ctrl;
  ctrl[i] = h;
  cloned_ctrl_base[i] = h;
}

inline void SetCtrl(size_t cap, ctrl_t* ctrl, size_t i, ctrl_t h,
                    size_t slot_size) {
  ABSL_SWISSTABLE_ASSERT(!IsSmallCapacity(cap));
  DoSanitizeOnSetCtrl(cap, ctrl, i, h, slot_size);
  SetCtrlNoSanitizeImpl(cap, ctrl, i, h);
}

inline void SetCtrl(size_t cap, ctrl_t* ctrl, size_t i, h2_t h,
                    size_t slot_size) {
  SetCtrl(cap, ctrl, i, static_cast<ctrl_t>(h), slot_size);
}

// Sets `ctrl[i]` to `ctrl_t::kSentinel`.
//
// Unlike setting it directly, this function will perform bounds checks and
// mirror the value to the cloned tail if necessary.
inline void BlockCtrl(size_t cap, ctrl_t* ctrl, size_t i) {
  ABSL_SWISSTABLE_ASSERT(!IsSmallCapacity(cap));
  SetCtrlNoSanitizeImpl(cap, ctrl, i, ctrl_t::kSentinel);
}

// Like SetCtrl, but in a single group table, we can save some operations when
// setting the cloned control byte.
inline void SetCtrlInSingleGroupTable(size_t cap, ctrl_t* ctrl, size_t i,
                                      ctrl_t h, size_t slot_size) {
  ABSL_SWISSTABLE_ASSERT(!IsSmallCapacity(cap));
  ABSL_SWISSTABLE_ASSERT(is_single_group(cap));
  DoSanitizeOnSetCtrl(cap, ctrl, i, h, slot_size);
  ctrl[i] = h;
  ctrl[i + cap + 1] = h;
}
// Overload for setting to an occupied `h2_t` rather than a special `ctrl_t`.
inline void SetCtrlInSingleGroupTable(size_t cap, ctrl_t* ctrl, size_t i,
                                      h2_t h, size_t slot_size) {
  SetCtrlInSingleGroupTable(cap, ctrl, i, static_cast<ctrl_t>(h), slot_size);
}

inline void TransferN(CommonFields& common,
                      const PolicyFunctions& __restrict policy, void* dst,
                      void* src, size_t count) {
  if (policy.transfer_n == nullptr) {
    std::memcpy(dst, src, policy.slot_size * count);
  } else {
    policy.transfer_n(&common, dst, src, count);
  }
}

void BlockControlBytes(size_t capacity, ctrl_t* ctrl,
                       size_t blocked_element_count) {
  ABSL_ASSUME(blocked_element_count <=
              HashtableInlineData::kMaxBlockedElementCount);
  while (blocked_element_count > 0) {
    BlockCtrl(capacity, ctrl, capacity - blocked_element_count);
    --blocked_element_count;
  }
}

void* DropDeletesWithoutResizeAndPrepareInsert(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    size_t new_hash, size_t capacity) {
  ABSL_SWISSTABLE_ASSERT(common.capacity() == capacity);
  ABSL_SWISSTABLE_ASSERT(IsValidCapacity(capacity));
  ABSL_SWISSTABLE_ASSERT(!is_single_group(capacity));
  ABSL_ASSUME(capacity > kMaxSmallCapacity);

  ctrl_t* ctrl = common.control();
  void* slot_array = common.slot_array(capacity);
  // Algorithm:
  // - mark all DELETED slots as EMPTY
  // - mark all FULL slots as DELETED
  // - for each slot marked as DELETED
  //     hash = Hash(element)
  //     target = find_first_non_full(hash)
  //     if target is in the same group
  //       mark slot as FULL
  //     else if target is EMPTY
  //       transfer element to target
  //       mark slot as EMPTY
  //       mark target as FULL
  //     else if target is DELETED
  //       swap current element with target element
  //       mark target as FULL
  //       repeat procedure for current slot with moved from element (target)
  const size_t blocked_element_count = common.blocked_element_count();
  ConvertDeletedToEmptyAndFullToDeleted(ctrl, capacity);
  BlockControlBytes(capacity, ctrl, blocked_element_count);
  const void* hash_fn = policy.hash_fn(common);
  auto hasher = policy.hash_slot;
  const size_t slot_size = policy.slot_size;
  const ProbeCapacity probe_capacity(capacity);

  size_t total_probe_length = 0;
  void* slot_ptr = SlotAddress(slot_array, 0, slot_size);

  // The index of an empty slot that can be used as temporary memory for
  // the swap operation.
  constexpr size_t kUnknownId = ~size_t{};
  size_t tmp_space_id = kUnknownId;

  for (size_t i = 0; i != capacity;
       ++i, slot_ptr = NextSlot(slot_ptr, slot_size)) {
    ABSL_SWISSTABLE_ASSERT(slot_ptr == SlotAddress(slot_array, i, slot_size));
    if (IsEmpty(ctrl[i])) {
      tmp_space_id = i;
      continue;
    }
    if (!IsDeleted(ctrl[i])) continue;
    const size_t hash = (*hasher)(hash_fn, slot_ptr, common.seed().seed());
    const size_t probe_offset = probe_capacity.H1ToOffset(H1(hash));
    const FindInfo target =
        find_first_non_full_from_offset(capacity, ctrl, probe_offset);
    const size_t new_i = target.offset;
    total_probe_length += target.probe_length;

    // Keep the element in place if `new_i == i` or both are in the first probe
    // group.
    const h2_t h2 = H2(hash);
    const bool in_first_group =
        probe_capacity.Distance(probe_offset, i) < Group::kWidth;

    if (ABSL_PREDICT_TRUE(new_i == i ||
                          (target.probe_length == 0 && in_first_group))) {
      SetCtrl(capacity, ctrl, i, h2, slot_size);
      continue;
    }

    void* new_slot_ptr = SlotAddress(slot_array, new_i, slot_size);
    if (IsEmpty(ctrl[new_i])) {
      // Transfer element to the empty spot.
      // SetCtrl poisons/unpoisons the slots so we have to call it at the
      // right time.
      SetCtrl(capacity, ctrl, new_i, h2, slot_size);
      TransferN(common, policy, new_slot_ptr, slot_ptr, 1);
      SetCtrl(capacity, ctrl, i, ctrl_t::kEmpty, slot_size);
      // Initialize or change empty space id.
      tmp_space_id = i;
    } else {
      ABSL_SWISSTABLE_ASSERT(IsDeleted(ctrl[new_i]));
      SetCtrl(capacity, ctrl, new_i, h2, slot_size);
      // Until we are done rehashing, DELETED marks previously FULL slots.

      if (tmp_space_id == kUnknownId) {
        tmp_space_id = FindEmptySlot(i + 1, capacity, ctrl);
      }
      void* tmp_space = SlotAddress(slot_array, tmp_space_id, slot_size);
      SanitizerUnpoisonMemoryRegion(tmp_space, slot_size);

      // Swap i and new_i elements.
      TransferN(common, policy, tmp_space, new_slot_ptr, 1);
      TransferN(common, policy, new_slot_ptr, slot_ptr, 1);
      TransferN(common, policy, slot_ptr, tmp_space, 1);

      SanitizerPoisonMemoryRegion(tmp_space, slot_size);

      // repeat the processing of the ith slot
      --i;
      slot_ptr = PrevSlot(slot_ptr, slot_size);
    }
  }
  // Prepare insert for the new element.
  common.increment_size();
  common.maybe_increment_generation_on_insert();
  ResetGrowthLeft(capacity, common.size() + blocked_element_count, common);
  FindInfo find_info = find_first_non_full(capacity, ctrl, new_hash);
  SetCtrl(capacity, ctrl, find_info.offset, H2(new_hash), slot_size);
  common.infoz().RecordInsertMiss(new_hash, find_info.probe_length);
  common.infoz().RecordRehash(total_probe_length);
  return SlotAddress(slot_array, find_info.offset, slot_size);
}

bool WasNeverFull(size_t capacity, ctrl_t* ctrl, size_t index) {
  if (is_single_group(capacity)) {
    return true;
  }
  const size_t index_before =
      ProbeCapacity(capacity).Distance(Group::kWidth, index);
  const auto empty_after = Group(ctrl + index).MaskEmpty();
  const auto empty_before = Group(ctrl + index_before).MaskEmpty();

  // We count how many consecutive non empties we have to the right and to the
  // left of `it`. If the sum is >= kWidth then there is at least one probe
  // window that might have seen a full group.
  return empty_before && empty_after &&
         static_cast<size_t>(empty_after.TrailingZeros()) +
                 empty_before.LeadingZeros() <
             Group::kWidth;
}

// Updates the control bytes to indicate a completely empty table such that all
// control bytes are kEmpty except for the kSentinel bytes.
// If the table has blocked elements, last `blocked_element_count` are set to
// kSentinel.
void ResetCtrl(size_t capacity, ctrl_t* ctrl, void* slot_array,
               size_t slot_size, size_t blocked_element_count) {
  ABSL_SWISSTABLE_ASSERT(IsCapacityValidForBlockedElements(capacity) ||
                         blocked_element_count == 0);
  static constexpr size_t kTwoGroupCapacity = 2 * Group::kWidth - 1;
  if (ABSL_PREDICT_TRUE(capacity <= kTwoGroupCapacity)) {
    if (IsSmallCapacity(capacity)) return;
    std::memset(ctrl, static_cast<int8_t>(ctrl_t::kEmpty), Group::kWidth);
    std::memset(ctrl + capacity, static_cast<int8_t>(ctrl_t::kEmpty),
                Group::kWidth);
    if (capacity == kTwoGroupCapacity) {
      std::memset(ctrl + Group::kWidth, static_cast<int8_t>(ctrl_t::kEmpty),
                  Group::kWidth);
    }
  } else {
    std::memset(ctrl, static_cast<int8_t>(ctrl_t::kEmpty),
                capacity + 1 + NumClonedBytes());
  }
  ctrl[capacity] = ctrl_t::kSentinel;
  SanitizerPoisonMemoryRegion(slot_array,
                              slot_size * (capacity - blocked_element_count));
  BlockControlBytes(capacity, ctrl, blocked_element_count);
}

// Initializes control bytes for growing from capacity 1 to 3.
// `orig_h2` is placed in the position `SooSlotIndex()`.
// `new_h2` is placed in the position `new_offset`.
ABSL_ATTRIBUTE_ALWAYS_INLINE inline void InitializeThreeElementsControlBytes(
    h2_t orig_h2, h2_t new_h2, size_t new_offset, ctrl_t* new_ctrl) {
  static constexpr size_t kNewCapacity = NextCapacity(SooCapacity());
  static_assert(kNewCapacity == 3);
  static_assert(is_single_group(kNewCapacity));
  static_assert(SooSlotIndex() == 1);
  ABSL_SWISSTABLE_ASSERT(new_offset == 0 || new_offset == 2);

  static constexpr uint64_t kEmptyXorSentinel =
      static_cast<uint8_t>(ctrl_t::kEmpty) ^
      static_cast<uint8_t>(ctrl_t::kSentinel);
  static constexpr uint64_t kEmpty64 = static_cast<uint8_t>(ctrl_t::kEmpty);
  static constexpr size_t kMirroredSooSlotIndex =
      SooSlotIndex() + kNewCapacity + 1;
  // The first 8 bytes, where SOO slot original and mirrored positions are
  // replaced with 0.
  // Result will look like: E0ESE0EE
  static constexpr uint64_t kFirstCtrlBytesWithZeroes =
      k8EmptyBytes ^ (kEmpty64 << (8 * SooSlotIndex())) ^
      (kEmptyXorSentinel << (8 * kNewCapacity)) ^
      (kEmpty64 << (8 * kMirroredSooSlotIndex));

  const uint64_t soo_h2 = static_cast<uint64_t>(orig_h2);
  const uint64_t new_h2_xor_empty =
      static_cast<uint64_t>(new_h2 ^ static_cast<uint8_t>(ctrl_t::kEmpty));
  // Fill the original and mirrored bytes for SOO slot.
  // Result will look like:
  // EHESEHEE
  // Where H = soo_h2, E = kEmpty, S = kSentinel.
  uint64_t first_ctrl_bytes =
      ((soo_h2 << (8 * SooSlotIndex())) | kFirstCtrlBytesWithZeroes) |
      (soo_h2 << (8 * kMirroredSooSlotIndex));
  // Replace original and mirrored empty bytes for the new position.
  // Result for new_offset 0 will look like:
  // NHESNHEE
  // Where H = soo_h2, N = H2(new_hash), E = kEmpty, S = kSentinel.
  // Result for new_offset 2 will look like:
  // EHNSEHNE
  first_ctrl_bytes ^= (new_h2_xor_empty << (8 * new_offset));
  size_t new_mirrored_offset = new_offset + kNewCapacity + 1;
  first_ctrl_bytes ^= (new_h2_xor_empty << (8 * new_mirrored_offset));

  // Fill last bytes with kEmpty.
  std::memset(new_ctrl + kNewCapacity, static_cast<int8_t>(ctrl_t::kEmpty),
              Group::kWidth);
  // Overwrite the first 8 bytes with first_ctrl_bytes.
  absl::little_endian::Store64(new_ctrl, first_ctrl_bytes);

  // Example for group size 16:
  // new_ctrl after 1st memset =      ???EEEEEEEEEEEEEEEE
  // new_offset 0:
  // new_ctrl after 2nd store  =      NHESNHEEEEEEEEEEEEE
  // new_offset 2:
  // new_ctrl after 2nd store  =      EHNSEHNEEEEEEEEEEEE

  // Example for group size 8:
  // new_ctrl after 1st memset =      ???EEEEEEEE
  // new_offset 0:
  // new_ctrl after 2nd store  =      NHESNHEEEEE
  // new_offset 2:
  // new_ctrl after 2nd store  =      EHNSEHNEEEE
}

size_t AllocatedCapacityForInfoz(const CommonFields& c) {
  return c.capacity() - c.blocked_element_count();
}

ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void ReportClearToInfoz(
    CommonFields& c) {
  c.infoz().RecordStorageChanged(0, AllocatedCapacityForInfoz(c));
}

// Clears the backing array and sets the common fields to the default values for
// empty non-allocated tables. REQUIRES: c.capacity > policy.soo_capacity.
void ClearBackingArrayNoReuse(CommonFields& c,
                              const AllocPolicy& __restrict policy) {
  ABSL_SWISSTABLE_ASSERT(c.capacity() > policy.soo_capacity());
  // We need to record infoz before calling dealloc, which will unregister
  // infoz. Check `IsSampled()` once so `c.infoz()` is not re-evaluated before
  // each cold Hashtablez call.
  if (HashtablezInfoHandle infoz = c.infoz();
      ABSL_PREDICT_FALSE(infoz.IsSampled())) {
    infoz.RecordClearedReservation();
    infoz.RecordStorageChanged(0, policy.soo_capacity());
    infoz.Unregister();
  }
  DeallocBackingArrayImpl(c, policy);
  c = policy.soo_enabled ? CommonFields{soo_tag_t{}}
                         : CommonFields{non_soo_tag_t{}};
}

template <bool kSooEnabled>
void* SingleSlotAddress(CommonFields& c) {
  return kSooEnabled ? c.soo_data() : c.single_non_soo_slot();
}

template <bool kSooEnabled>
void DecrementSmallSize(CommonFields& c) {
  if constexpr (kSooEnabled) {
    c.set_empty_soo();
  } else {
    c.decrement_small_size();
  }
}

}  // namespace

void EraseMetaOnlySmall(CommonFields& c, bool soo_enabled, size_t slot_size) {
  ABSL_SWISSTABLE_ASSERT(c.is_small());
  if (soo_enabled) {
    c.set_empty_soo();
    return;
  }
  c.decrement_small_size();
  c.infoz().RecordErase();
  SanitizerPoisonMemoryRegion(SingleSlotAddress</*kSooEnabled=*/false>(c),
                              slot_size);
}

void EraseMetaOnlyLarge(CommonFields& c, size_t index, size_t slot_size) {
  ABSL_SWISSTABLE_ASSERT(!c.is_small());
  ABSL_SWISSTABLE_ASSERT(IsFull(c.control()[index]) &&
                         "erasing a dangling iterator");
  c.decrement_size();
  c.infoz().RecordErase();

  const size_t cap = c.capacity();
  ctrl_t* ctrl = c.control();
  if (WasNeverFull(cap, ctrl, index)) {
    SetCtrl(cap, ctrl, index, ctrl_t::kEmpty, slot_size);
    c.OverwriteFullAsEmpty();
    return;
  }

  c.OverwriteFullAsDeleted();
  SetCtrl(cap, ctrl, index, ctrl_t::kDeleted, slot_size);
}

void ClearBackingArray(CommonFields& c,
                       const AllocPolicy& __restrict policy, bool reuse) {
  ABSL_SWISSTABLE_ASSERT(c.capacity() > kMaxSmallCapacity);
  if (reuse) {
    const size_t blocked_element_count = c.blocked_element_count();
    c.set_size_to_zero();
    size_t cap = c.capacity();
    ctrl_t* ctrl = c.control();
    void* slot_array = c.slot_array(cap);
    ABSL_SWISSTABLE_ASSERT(cap > policy.soo_capacity());
    ResetCtrl(cap, ctrl, slot_array, policy.slot_size, blocked_element_count);
    ResetGrowthLeft(cap, blocked_element_count, c);
    ABSL_SWISSTABLE_ASSERT(c.blocked_element_count() == blocked_element_count);
    if (c.has_infoz()) {
      ReportClearToInfoz(c);
    }
  } else {
    ClearBackingArrayNoReuse(c, policy);
  }
}

void DestroySlots(CommonFields& c, size_t slot_size,
                  DestroySlotFn destroy_slot) {
  ABSL_SWISSTABLE_ASSERT(!c.is_small());
  ABSL_SWISSTABLE_ASSERT(destroy_slot != nullptr);
  auto destroy_slot_wrapper = [&](const ctrl_t*, void* slot) {
    destroy_slot(&c, slot);
  };
  if constexpr (SwisstableGenerationsOrDebugEnabled()) {
    CommonFields common_copy(non_soo_tag_t{}, c);
    c.set_capacity(HashtableCapacity::CreateDestroyed());
    IterateOverFullSlotsImpl(common_copy, slot_size, destroy_slot_wrapper);
    c.set_capacity(common_copy.capacity());
  } else {
    IterateOverFullSlotsImpl(c, slot_size, destroy_slot_wrapper);
  }
}

template <bool kSooEnabled>
void Clear(CommonFields& c, const AllocPolicy& __restrict policy,
           DestroySlotFn destroy_slot) {
  if (SwisstableGenerationsEnabled() &&
      c.maybe_invalid_capacity().IsMovedFrom()) {
    c.set_capacity(policy.soo_capacity());
  }
  c.AssertNotDebugCapacity();
  const size_t cap = c.capacity();
  if constexpr (kSooEnabled) {
    ABSL_ASSUME(cap > 0);
  }
  if (c.is_small()) {
    // In the small case, we keep the backing array allocation because the
    // memory overhead is small compared to the potential benefits of reuse.
    if (!c.empty_when_small()) {
      if (destroy_slot != nullptr) {
        destroy_slot(&c, SingleSlotAddress<kSooEnabled>(c));
      }
      DecrementSmallSize<kSooEnabled>(c);
      if constexpr (!kSooEnabled) {
        c.increment_generation();
        SanitizerPoisonMemoryRegion(
            SingleSlotAddress</*kSooEnabled=*/false>(c), policy.slot_size);
      }
      c.infoz().RecordStorageChanged(0, cap);
    }
  } else {
    if (destroy_slot != nullptr) {
      DestroySlots(c, policy.slot_size, destroy_slot);
    }
    // Iterating over this container is O(bucket_count()). When bucket_count()
    // is much greater than size(), iteration becomes prohibitively expensive.
    ClearBackingArrayNoReuse(c, policy);
  }
  c.set_reserved_growth(0);
  c.set_reservation_size(0);
}

template <bool kSooEnabled>
void Destruct(CommonFields& c, const DtorPolicy& __restrict policy,
              DeallocBackingArrayFn dealloc, void* alloc) {
  if constexpr (kSooEnabled) {
    ABSL_SWISSTABLE_ASSERT(!c.is_small() || !c.empty());
    if (c.is_small()) {
      ABSL_SWISSTABLE_ASSERT(policy.destroy_slot != nullptr);
      policy.destroy_slot(&c, c.soo_data());
      return;
    }
  } else {
    ABSL_SWISSTABLE_ASSERT(c.capacity() > 0);
  }
  if (policy.destroy_slot != nullptr) {
    if (!kSooEnabled && c.is_small()) {
      if (!c.empty_when_small()) {
        static_assert(kMaxSmallCapacity == 1);
        policy.destroy_slot(&c, c.single_non_soo_slot());
      }
    } else {
      DestroySlots(c, policy.slot_size, policy.destroy_slot);
    }
  }
  UnregisterAndDeallocBackingArray(c, policy, dealloc, alloc);
}
template <bool kSooEnabled>
void Destruct(CommonFields& c, const DtorPolicy& __restrict policy,
              DeallocBackingArrayFn dealloc) {
  Destruct<kSooEnabled>(c, policy, dealloc, /*alloc=*/&c);
}
template <bool kSooEnabled>
void Destruct(CommonFields& c, const DtorPolicy& __restrict policy) {
  Destruct<kSooEnabled>(c, policy, kStandardDeallocBackingArrayFn);
}

void AssertHashEqConsistentImpl(CommonFields& common, const void* hash_fn,
                                HashSlotFn hash_slot, size_t slot_size,
                                bool soo_enabled, size_t hash, const void* key,
                                EqualToKeyFn equal) {
  const size_t seed = common.seed().seed();

  const auto assert_consistent = [&](const ctrl_t*, void* slot) {
    const bool is_key_equal = equal(&common, key, slot);
    if (!is_key_equal) return;

    [[maybe_unused]] const bool is_hash_equal =
        hash == hash_slot(hash_fn, slot, seed);
    assert((!is_key_equal || is_hash_equal) &&
           "eq(k1, k2) must imply that hash(k1) == hash(k2). "
           "hash/eq functors are inconsistent.");
  };

  if (common.is_small()) {
    assert_consistent(
        /*unused*/ nullptr,
        soo_enabled ? SingleSlotAddress</*kSooEnabled=*/true>(common)
                           : SingleSlotAddress</*kSooEnabled=*/false>(common));
    return;
  }
  // We only do validation for small tables so that it's constant time.
  if (common.capacity() > 16) return;
  IterateOverFullSlots(common, slot_size, assert_consistent);
}

namespace {

// Finds the first non-full slot in the probe sequence starting at initial
// probe offset `offset` in the large table with control bytes `new_ctrl`, marks
// it as full with `h2` and transfers `src_slot` into it. `new_ctrl` is passed
// explicitly rather than read from `c` so that the function can be used while
// `c` still stores SOO data in place of the control pointer. This function is
// shared by the cold paths that move elements to new positions (growth of
// probed elements, rehash and reserve). Returns the probe length.
ABSL_ATTRIBUTE_NOINLINE size_t TransferSlotToNewPosition(
    CommonFields& c, const PolicyFunctions& __restrict policy, ctrl_t* new_ctrl,
    void* src_slot, size_t offset, h2_t h2) {
  const size_t new_capacity = c.capacity();
  ABSL_SWISSTABLE_ASSERT(!IsSmallCapacity(new_capacity));
  const FindInfo target =
      find_first_non_full_from_offset(new_capacity, new_ctrl, offset);
  ABSL_SWISSTABLE_ASSERT(IsEmptyOrDeleted(new_ctrl[target.offset]));
  const size_t slot_size = policy.slot_size;
  SetCtrl(new_capacity, new_ctrl, target.offset, h2, slot_size);
  void* dst_slot =
      SlotAddress(new_ctrl + NumControlBytesForLargeTable(new_capacity),
                  target.offset, slot_size);
  TransferN(c, policy, dst_slot, src_slot, 1);
  return target.probe_length;
}

// Hot transfer loop for large-to-large resize and rehash. Scans `old_ctrl` via
// `IterateOverFullSlotsImpl`, probes the first destination group directly with
// `MaskEmpty()`, and specializes common relocatable slot sizes.
template <size_t kFixedSlotSize, bool kRelocatable>
ABSL_ATTRIBUTE_NOINLINE size_t FindNewPositionsAndTransferSlotsLarge(
    CommonFields& __restrict common, const PolicyFunctions& __restrict policy,
    const ctrl_t* __restrict old_ctrl, void* __restrict old_slots,
    size_t old_size, ctrl_t* __restrict new_ctrl) {
  const size_t new_capacity = common.capacity();
  ABSL_SWISSTABLE_ASSERT(!IsSmallCapacity(new_capacity) && old_size > 0);
  ABSL_SWISSTABLE_ASSERT(kRelocatable == (policy.transfer_n == nullptr));
  ABSL_ASSUME(old_size > 0);

  const void* const hash_fn = policy.hash_fn(common);
  const HashSlotFn hash_slot = policy.hash_slot;
  const size_t seed = common.seed().seed();
  const size_t slot_size =
      kFixedSlotSize != 0 ? kFixedSlotSize : policy.slot_size;
  [[maybe_unused]] const TransferNFn transfer_n = policy.transfer_n;
  const ProbeCapacity new_probe_cap(new_capacity);
  void* const new_slots = new_ctrl + NumControlBytesForLargeTable(new_capacity);

  size_t total_probe_length = 0;
  IterateOverFullSlotsImpl(
      old_ctrl, old_slots, old_size, slot_size,
      [&](const ctrl_t*, void* src_slot) {
        const size_t hash = hash_slot(hash_fn, src_slot, seed);
        const size_t offset = new_probe_cap.H1ToOffset(H1(hash));
        size_t dst_offset;
        if (const auto mask =
                GroupFullEmptyOrDeleted(new_ctrl + offset).MaskEmpty();
            ABSL_PREDICT_TRUE(mask)) {
          dst_offset = new_probe_cap.Wrap(offset + mask.LowestBitSet());
        } else {
          const FindInfo target = find_first_non_full_after_first_group(
              new_probe_cap, new_ctrl, offset);
          dst_offset = target.offset;
          total_probe_length += target.probe_length;
        }
        ABSL_SWISSTABLE_ASSERT(IsEmpty(new_ctrl[dst_offset]));
        SetCtrl(new_capacity, new_ctrl, dst_offset, H2(hash), slot_size);
        void* const dst_slot = SlotAddress(new_slots, dst_offset, slot_size);
        if constexpr (kRelocatable) {
          std::memcpy(dst_slot, src_slot, slot_size);
        } else {
          transfer_n(&common, dst_slot, src_slot, 1);
        }
      });
  return total_probe_length;
}

// Iterates over full slots in the old table, finds new positions for them and
// transfers the slots to the new backing array (`new_ctrl`, `new_slots`).
// `common` must already have the new capacity and the new seed. `new_ctrl` and
// `new_slots` are passed explicitly rather than read from `common` so that the
// old slot may still be stored inline in `common` (full SOO table).
// This function is used for reserving or rehashing non-empty tables.
// This use case is rare so the function is type erased.
// Returns the total probe length.
size_t FindNewPositionsAndTransferSlots(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    const ctrl_t* old_ctrl, void* old_slots, size_t old_capacity,
    size_t old_size, ctrl_t* new_ctrl, void* new_slots) {
  if (ABSL_PREDICT_FALSE(old_size == 0)) return 0;
  const size_t new_capacity = common.capacity();
  if (ABSL_PREDICT_FALSE(IsSmallCapacity(new_capacity))) {
    ABSL_SWISSTABLE_ASSERT(old_size == 1);
    void* src = IsSmallCapacity(old_capacity)
                    ? old_slots
                    : SlotAddress(old_slots,
                                  FindFirstFullSlot(0, old_capacity, old_ctrl),
                                  policy.slot_size);
    TransferN(common, policy, new_slots, src, 1);
    return 0;
  }
  if (ABSL_PREDICT_FALSE(IsSmallCapacity(old_capacity))) {
    ABSL_SWISSTABLE_ASSERT(old_size == 1);
    const size_t hash = policy.hash_slot(policy.hash_fn(common), old_slots,
                                         common.seed().seed());
    return TransferSlotToNewPosition(
        common, policy, new_ctrl, old_slots,
        ProbeCapacity(new_capacity).H1ToOffset(H1(hash)), H2(hash));
  }
  if (policy.transfer_n != nullptr) {
    return FindNewPositionsAndTransferSlotsLarge<0, false>(
        common, policy, old_ctrl, old_slots, old_size, new_ctrl);
  }
  switch (policy.slot_size) {
    case 4:
      return FindNewPositionsAndTransferSlotsLarge<4, true>(
          common, policy, old_ctrl, old_slots, old_size, new_ctrl);
    case 8:
      return FindNewPositionsAndTransferSlotsLarge<8, true>(
          common, policy, old_ctrl, old_slots, old_size, new_ctrl);
    case 16:
      return FindNewPositionsAndTransferSlotsLarge<16, true>(
          common, policy, old_ctrl, old_slots, old_size, new_ctrl);
    case 24:
      return FindNewPositionsAndTransferSlotsLarge<24, true>(
          common, policy, old_ctrl, old_slots, old_size, new_ctrl);
    case 32:
      return FindNewPositionsAndTransferSlotsLarge<32, true>(
          common, policy, old_ctrl, old_slots, old_size, new_ctrl);
    default:
      return FindNewPositionsAndTransferSlotsLarge<0, true>(
          common, policy, old_ctrl, old_slots, old_size, new_ctrl);
  }
}

ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void ReportGrowthToInfozImpl(
    CommonFields& common, HashtablezInfoHandle infoz, size_t hash,
    size_t total_probe_length, size_t distance_from_desired) {
  infoz.RecordStorageChanged(common.size() - 1,
                             AllocatedCapacityForInfoz(common));
  infoz.RecordRehash(total_probe_length);
  infoz.RecordInsertMiss(hash, distance_from_desired);
  common.set_has_infoz();
  common.set_infoz(infoz);
}

// Specialization to avoid passing two 0s from hot function.
ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void
ReportSingleGroupTableGrowthToInfoz(CommonFields& common, ctrl_t* old_ctrl,
                                    size_t hash) {
  ReportGrowthToInfozImpl(common, common.infoz_from_control(old_ctrl), hash,
                          /*total_probe_length=*/0,
                          /*distance_from_desired=*/0);
}

// Specialization that computes hash and generates new seed.
ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void
ReportSingleElementTableGrowthToInfozAndForceSample(
    CommonFields& common, const AllocPolicy& __restrict policy,
    EncodedHashKey hasher, HashForKeyFn get_hash) {
  HashtablezInfoHandle infoz = ForcedTrySample(policy);
  common.generate_new_seed(/*has_infoz=*/true);
  ReportGrowthToInfozImpl(common, infoz, HashForKey(common, hasher, get_hash),
                          /*total_probe_length=*/0,
                          /*distance_from_desired=*/0);
}

// Outlines cold infoz recording so callers do not inline infoz extraction
// or spill registers across SetCtrl. `common` is first and `hash` is third to
// match argument order in callers.
ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void ReportInsertMissToInfoz(
    CommonFields& common, size_t probe_length, size_t hash) {
  common.infoz().RecordInsertMiss(hash, probe_length);
}

// Outlines cold infoz recording with computation of hash so callers can
// avoid calling the hash function and seed extraction in the hot path.
// `common` is first and `get_hash` is third to match argument order in callers.
ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void
ReportInsertMissToInfozAndComputeHash(CommonFields& common, size_t probe_length,
                                      EncodedHashKey hasher,
                                      HashForKeyFn get_hash) {
  common.infoz().RecordInsertMiss(HashForKey(common, hasher, get_hash),
                                  probe_length);
}

// Outlines cold infoz recording with computation of probe_length and slot
// address so callers can skip tracking probe_length and tail-call without
// keeping the slot address live across a call (which would cost a callee-saved
// register and a stack frame on every insert).
// (Returning a value passed in by the caller doesn't work: the compiler infers
// that and keeps the caller's copy alive across the call instead.)
ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void*
ReportInsertMissToInfozAndGetSlot(CommonFields& common, size_t slot_size,
                                  size_t hash, size_t target) {
  const ProbeCapacity probe_capacity(common.capacity_impl());
  const size_t cap = probe_capacity.capacity();
  auto seq = probe(probe_capacity, hash);
  while (probe_capacity.Distance(seq.offset(), target) >= Group::kWidth) {
    seq.next();
  }
  common.infoz().RecordInsertMiss(hash, seq.index());
  return SlotAddress(common.slot_array(cap), target, slot_size);
}

ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void ReportGrowthToInfoz(
    CommonFields& common, ctrl_t* old_ctrl, size_t hash,
    size_t total_probe_length, size_t distance_from_desired) {
  ReportGrowthToInfozImpl(common, common.infoz_from_control(old_ctrl), hash,
                          total_probe_length, distance_from_desired);
}

ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void ReportResizeToInfoz(
    CommonFields& common, HashtablezInfoHandle infoz,
    size_t total_probe_length) {
  infoz.RecordStorageChanged(common.size(), AllocatedCapacityForInfoz(common));
  infoz.RecordRehash(total_probe_length);
  common.set_has_infoz();
  common.set_infoz(infoz);
}

ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void
ReportResizeToInfozAndForceSample(CommonFields& common,
                                  const AllocPolicy& __restrict policy) {
  ReportResizeToInfoz(common, ForcedTrySample(policy),
                      /*total_probe_length=*/0);
}

ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void ReportReserveToInfoz(
    CommonFields& common, size_t new_size) {
  common.infoz().RecordReservation(new_size);
}

struct BackingArrayPtrs {
  ctrl_t* ctrl;
  void* slots;
};

BackingArrayPtrs InitBackingArrayPtrs(CommonFields& common, char* mem,
                                      const RawHashSetLayout& layout) {
  const GenerationType old_generation = common.generation();
  common.set_generation_ptr(
      reinterpret_cast<GenerationType*>(mem + layout.generation_offset()));
  common.set_generation(NextGeneration(old_generation));

  return {reinterpret_cast<ctrl_t*>(mem + layout.control_offset()),
          mem + layout.slot_offset()};
}

BackingArrayPtrs AllocBackingArray(
    CommonFields& common, const AllocPolicy& __restrict policy,
    const RawHashSetLayout& layout) {
  // Perform a direct call in the common case to allow for profile-guided
  // heap optimization (PGHO) to understand which allocation function is used.
  char* mem = static_cast<char*>(
      ABSL_PREDICT_TRUE(!policy.is_custom_alloc)
          ? AllocateBackingArray<kStandardBackingArrayAlignment,
                                 std::allocator<char>>(&common,
                                                       layout.alloc_size())
          : CustomAllocate(layout.alloc_size(), policy, common));
  return InitBackingArrayPtrs(common, mem, layout);
}

BackingArrayPtrs AllocBackingArray(
    CommonFields& common, const AllocPolicy& __restrict policy,
    size_t new_capacity, size_t slot_size, bool has_infoz,
    size_t blocked_element_count) {
  return AllocBackingArray(
      common, policy,
      RawHashSetLayout(new_capacity, slot_size, policy.slot_align_mask,
                       has_infoz, blocked_element_count));
}

BackingArrayPtrs AllocBackingArrayMaybeSizeReturning(
    CommonFields& common, const AllocPolicy& __restrict policy,
    size_t& new_capacity, size_t slot_size, bool has_infoz,
    size_t blocked_element_count,
    [[maybe_unused]] bool allow_size_returning_new) {
  return AllocBackingArray(common, policy, new_capacity, slot_size, has_infoz,
                           blocked_element_count);
}

void ResizeEmptyNonAllocatedTableImpl(CommonFields& common,
                                      const AllocPolicy& __restrict policy,
                                      size_t new_capacity,
                                      size_t blocked_element_count,
                                      bool force_infoz,
                                      bool allow_size_returning_new = false) {
  ABSL_SWISSTABLE_ASSERT(IsValidCapacity(new_capacity));
  ABSL_SWISSTABLE_ASSERT(new_capacity > policy.soo_capacity());
  ABSL_SWISSTABLE_ASSERT(!force_infoz || policy.soo_enabled);
  ABSL_SWISSTABLE_ASSERT(common.capacity() == policy.soo_capacity());
  ABSL_SWISSTABLE_ASSERT(common.empty());
  const size_t slot_size = policy.slot_size;
  const bool has_infoz = policy.is_hashtablez_enabled &&
                         (force_infoz || ShouldSampleNextTable());

  const auto [new_ctrl, new_slots] = AllocBackingArrayMaybeSizeReturning(
      common, policy, new_capacity, slot_size, has_infoz, blocked_element_count,
      allow_size_returning_new);
  common.set_capacity(new_capacity);
  common.init_blocked_element_count(blocked_element_count);
  common.set_control(new_ctrl);
  common.set_size_to_zero();
  common.generate_new_seed(has_infoz);

  ResetCtrl(new_capacity, new_ctrl, new_slots, slot_size,
            blocked_element_count);
  ResetGrowthLeft(new_capacity, blocked_element_count, common);

  if (ABSL_PREDICT_FALSE(has_infoz)) {
    ReportResizeToInfozAndForceSample(common, policy);
  }
}

void AssertSoo([[maybe_unused]] CommonFields& common,
               [[maybe_unused]] const AllocPolicy& __restrict
                   policy) {
  ABSL_SWISSTABLE_ASSERT(policy.soo_enabled);
  ABSL_SWISSTABLE_ASSERT(common.capacity() == policy.soo_capacity());
}
void AssertFullSoo([[maybe_unused]] CommonFields& common,
                   [[maybe_unused]] const AllocPolicy& __restrict
                       policy) {
  AssertSoo(common, policy);
  ABSL_SWISSTABLE_ASSERT(common.size() == policy.soo_capacity());
}

// Kept as a separate function (rather than inlined into its single caller
// `ResizeTableWithSeedChangeImpl`) so that `was_soo` and `common.capacity()`
// are only evaluated for the assertions: `ResizeTableWithSeedChangeImpl` reads
// them later, after a possible early return, and computing them up front would
// keep the values live (in registers or spilled) across that path.
void AssertResizeTableWithSeedChangePreconditions(
    [[maybe_unused]] CommonFields& common,
    [[maybe_unused]] const AllocPolicy& __restrict policy,
    [[maybe_unused]] size_t new_capacity,
    [[maybe_unused]] bool force_sample_soo) {
  ABSL_SWISSTABLE_ASSERT(IsValidCapacity(new_capacity));
  ABSL_SWISSTABLE_ASSERT(new_capacity > policy.soo_capacity());
  [[maybe_unused]] const bool was_soo =
      common.capacity() == policy.soo_capacity();
  ABSL_SWISSTABLE_ASSERT(!was_soo || common.size() == policy.soo_capacity());
  ABSL_SWISSTABLE_ASSERT(!force_sample_soo || was_soo);
}

// Resizes an allocated table or a full SOO table to `new_capacity`, changes the
// table seed and transfers all elements to the new backing array.
// Allocated tables keep their infoz. If `force_sample_soo`, the table must be a
// full SOO table and it is forced to be sampled. If the table was still not
// sampled, it is not resized.
// It is rare to resize a table that is not empty or to resize an SOO table to
// a large size, so this function is shared by all such cases and is kept out of
// line.
// Requires:
//   1. `new_capacity > policy.soo_capacity()`.
//   2. `common.capacity() > policy.soo_capacity()` OR `!common.empty()`.
ABSL_ATTRIBUTE_NOINLINE void ResizeTableWithSeedChangeImpl(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    size_t new_capacity, bool force_sample_soo,
    bool allow_size_returning_new = false) {
  const AllocPolicy& alloc_policy = *policy.alloc_policy;
  AssertResizeTableWithSeedChangePreconditions(common, alloc_policy,
                                               new_capacity, force_sample_soo);
  // Note: `has_infoz` determines the layout of the backing array and may be
  // set even if `infoz` is not sampled (see
  // `ReportResizeToInfozAndForceSample`).
  HashtablezInfoHandle infoz;
  bool has_infoz;
  if (force_sample_soo) {
    infoz = ForcedTrySample(alloc_policy);
    // If the table was not sampled (including when hashtablez is disabled for
    // this table), do not resize.
    if (!infoz.IsSampled()) return;
    has_infoz = true;
  } else {
    has_infoz = common.has_infoz();
    infoz = common.infoz();
  }
  const size_t old_capacity = common.capacity();
  const size_t old_size = common.size();
  const bool was_soo = old_capacity == alloc_policy.soo_capacity();
  // `old_ctrl` is not used for SOO tables.
  ctrl_t* const old_ctrl = was_soo ? nullptr : common.control();
  void* const old_slots = was_soo ? common.soo_data()
                                  : (IsSmallCapacity(old_capacity)
                                         ? common.single_non_soo_slot()
                                         : common.slot_array(old_capacity));
  const size_t old_blocked_element_count = common.blocked_element_count();
  const size_t slot_size = policy.slot_size;

  const auto [new_ctrl, new_slots] = AllocBackingArrayMaybeSizeReturning(
      common, alloc_policy, new_capacity, slot_size, has_infoz,
      /*blocked_element_count=*/0, allow_size_returning_new);
  common.set_capacity(new_capacity);
  common.set_blocked_element_count_to_zero();
  common.generate_new_seed(has_infoz);
  ResetCtrl(new_capacity, new_ctrl, new_slots, slot_size,
            /*blocked_element_count=*/0);
  const size_t total_probe_length = FindNewPositionsAndTransferSlots(
      common, policy, old_ctrl, old_slots, old_capacity, old_size, new_ctrl,
      new_slots);
  // Control is set in `common` only after the transfer to avoid overriding
  // the SOO data.
  common.set_control(new_ctrl);
  common.set_size(old_size);
  // `old_ctrl` is `nullptr` iff `was_soo`. Checking `old_ctrl != nullptr`
  // instead of `!was_soo` avoids keeping `was_soo` (or `soo_capacity`) live
  // across the calls above, since `old_ctrl` is already kept live for
  // `DeallocBackingArrayImpl`.
  if (old_ctrl != nullptr) {
    DeallocBackingArrayImpl(common, alloc_policy, old_capacity, old_ctrl,
                            slot_size, has_infoz, old_blocked_element_count);
  }
  ResetGrowthLeft(new_capacity, old_size, common);
  if (ABSL_PREDICT_FALSE(has_infoz)) {
    ReportResizeToInfoz(common, infoz, total_probe_length);
  }
}

void GrowIntoSingleGroupShuffleControlBytes(ctrl_t* __restrict old_ctrl,
                                            size_t old_capacity,
                                            size_t old_blocked_element_count,
                                            ctrl_t* __restrict new_ctrl,
                                            size_t new_capacity) {
  ABSL_SWISSTABLE_ASSERT(is_single_group(new_capacity));
  constexpr size_t kHalfWidth = Group::kWidth / 2;
  ABSL_ASSUME(old_capacity < kHalfWidth);
  ABSL_ASSUME(old_capacity > 0);
  static_assert(Group::kWidth == 8 || Group::kWidth == 16,
                "Group size is not supported.");

  // NOTE: operations are done with compile time known size = 8.
  // Compiler optimizes that into single ASM operation.

  // Load the bytes from old_capacity. This contains
  // - the sentinel byte
  // - all the old control bytes
  // - the rest is filled with kEmpty bytes
  // Example:
  // old_ctrl =     012S012EEEEEEEEE...
  // copied_bytes = S012EEEE
  // Example with blocked elements:
  // old_ctrl =     01SS01SEEEEEEEEE...
  // copied_bytes = S01SEEEE
  uint64_t copied_bytes = absl::little_endian::Load64(old_ctrl + old_capacity);

  // We change the sentinel byte to kEmpty before storing to both the start of
  // the new_ctrl, and past the end of the new_ctrl later for the new cloned
  // bytes. Note that this is faster than setting the sentinel byte to kEmpty
  // after the copy directly in new_ctrl because we are limited on store
  // bandwidth.
  static constexpr uint64_t kEmptyXorSentinel =
      static_cast<uint8_t>(ctrl_t::kEmpty) ^
      static_cast<uint8_t>(ctrl_t::kSentinel);

  // Replace the first byte kSentinel with kEmpty.
  // Resulting bytes will be shifted by one byte old control blocks.
  // Example:
  // old_ctrl = 012S012EEEEEEEEE...
  // before =   S012EEEE
  // after  =   E012EEEE
  copied_bytes ^= kEmptyXorSentinel;

  if (ABSL_PREDICT_FALSE(old_blocked_element_count > 0)) {
    // Replacing blocked sentinel elements with kEmpty.
    static constexpr uint64_t kAllBytesEmptyXorSentinel =
        kEmptyXorSentinel * uint64_t{0x0101010101010101};
    uint64_t blocked_mask = kAllBytesEmptyXorSentinel;
    // Keep old_blocked_element_count bytes in the mask.
    blocked_mask >>= 64 - old_blocked_element_count * 8;
    // Shift the mask to the start of the blocked elements bytes.
    blocked_mask <<= (old_capacity - old_blocked_element_count + 1) * 8;
    // Example with blocked elements:
    // old_ctrl = 0SSS0SSEEEEEEEEE...
    // before =   E0SSEEEE
    // after  =   E0EEEEEE
    copied_bytes ^= blocked_mask;
  }

  if (Group::kWidth == 8) {
    // With group size 8, we can grow with two write operations.
    ABSL_SWISSTABLE_ASSERT(old_capacity < 8 &&
                           "old_capacity is too large for group size 8");
    absl::little_endian::Store64(new_ctrl, copied_bytes);

    static constexpr uint64_t kSentinal64 =
        static_cast<uint8_t>(ctrl_t::kSentinel);

    // Prepend kSentinel byte to the beginning of copied_bytes.
    // We have maximum 3 non-empty bytes at the beginning of copied_bytes for
    // group size 8.
    // Example:
    // old_ctrl = 012S012EEEE
    // before =   E012EEEE
    // after  =   SE012EEE
    copied_bytes = (copied_bytes << 8) ^ kSentinal64;
    absl::little_endian::Store64(new_ctrl + new_capacity, copied_bytes);
    // Example for capacity 3:
    // old_ctrl = 012S012EEEE
    // After the first store:
    //           >!
    // new_ctrl = E012EEEE???????
    // After the second store:
    //                  >!
    // new_ctrl = E012EEESE012EEE
    return;
  }

  ABSL_SWISSTABLE_ASSERT(Group::kWidth == 16);  // NOLINT(misc-static-assert)

  // Fill the second half of the main control bytes with kEmpty.
  // For small capacity that may write into mirrored control bytes.
  // It is fine as we will overwrite all the bytes later.
  std::memset(new_ctrl + kHalfWidth, static_cast<int8_t>(ctrl_t::kEmpty),
              kHalfWidth);
  // Fill the second half of the mirrored control bytes with kEmpty.
  std::memset(new_ctrl + new_capacity + kHalfWidth,
              static_cast<int8_t>(ctrl_t::kEmpty), kHalfWidth);
  // Copy the first half of the non-mirrored control bytes.
  absl::little_endian::Store64(new_ctrl, copied_bytes);
  new_ctrl[new_capacity] = ctrl_t::kSentinel;
  // Copy the first half of the mirrored control bytes.
  absl::little_endian::Store64(new_ctrl + new_capacity + 1, copied_bytes);

  // Example for growth capacity 1->3:
  // old_ctrl =                  0S0EEEEEEEEEEEEEE
  // new_ctrl at the end =       E0ESE0EEEEEEEEEEEEE
  //                                    >!
  // new_ctrl after 1st memset = ????????EEEEEEEE???
  //                                       >!
  // new_ctrl after 2nd memset = ????????EEEEEEEEEEE
  //                            >!
  // new_ctrl after 1st store =  E0EEEEEEEEEEEEEEEEE
  // new_ctrl after kSentinel =  E0ESEEEEEEEEEEEEEEE
  //                                >!
  // new_ctrl after 2nd store =  E0ESE0EEEEEEEEEEEEE

  // Example for growth capacity 3->7:
  // old_ctrl =                  012S012EEEEEEEEEEEE
  // new_ctrl at the end =       E012EEESE012EEEEEEEEEEE
  //                                    >!
  // new_ctrl after 1st memset = ????????EEEEEEEE???????
  //                                           >!
  // new_ctrl after 2nd memset = ????????EEEEEEEEEEEEEEE
  //                            >!
  // new_ctrl after 1st store =  E012EEEEEEEEEEEEEEEEEEE
  // new_ctrl after kSentinel =  E012EEESEEEEEEEEEEEEEEE
  //                                >!
  // new_ctrl after 2nd store =  E012EEESE012EEEEEEEEEEE

  // Example for growth capacity 7->15:
  // old_ctrl =                  0123456S0123456EEEEEEEE
  // new_ctrl at the end =       E0123456EEEEEEESE0123456EEEEEEE
  //                                    >!
  // new_ctrl after 1st memset = ????????EEEEEEEE???????????????
  //                                                   >!
  // new_ctrl after 2nd memset = ????????EEEEEEEE???????EEEEEEEE
  //                            >!
  // new_ctrl after 1st store =  E0123456EEEEEEEE???????EEEEEEEE
  // new_ctrl after kSentinel =  E0123456EEEEEEES???????EEEEEEEE
  //                                            >!
  // new_ctrl after 2nd store =  E0123456EEEEEEESE0123456EEEEEEE
}

// Size of the buffer we allocate on stack for storing probed elements in
// GrowToNextCapacity algorithm.
constexpr size_t kProbedElementsBufferSize = 512;

// Decodes information about probed elements from contiguous memory.
// Finds new position for each element and transfers it to the new slots.
// Returns the total probe length.
template <typename ProbedItem>
ABSL_ATTRIBUTE_NOINLINE size_t DecodeAndInsertImpl(
    CommonFields& c, const PolicyFunctions& __restrict policy,
    const ProbedItem* start, const ProbedItem* end, void* old_slots) {
  ABSL_SWISSTABLE_ASSERT(!c.is_small());
  ctrl_t* new_ctrl = c.control();
  const size_t slot_size = policy.slot_size;
  size_t total_probe_length = 0;
  for (; start < end; ++start) {
    const size_t old_index = static_cast<size_t>(start->source_offset);
    ABSL_SWISSTABLE_ASSERT(old_index < c.capacity() / 2);
    total_probe_length += TransferSlotToNewPosition(
        c, policy, new_ctrl, SlotAddress(old_slots, old_index, slot_size),
        static_cast<size_t>(start->new_offset), static_cast<h2_t>(start->h2));
  }
  return total_probe_length;
}

// Sentinel value for the start of marked elements.
// Signals that there are no marked elements.
constexpr size_t kNoMarkedElementsSentinel = ~size_t{};

// Process probed elements that did not fit into available buffers.
// We marked them in control bytes as kMarkedForSlowTransfer.
// Hash recomputation and full probing is done here.
// This use case should be extremely rare.
ABSL_ATTRIBUTE_NOINLINE size_t ProcessProbedMarkedElements(
    CommonFields& c, const PolicyFunctions& __restrict policy, ctrl_t* old_ctrl,
    void* old_slots, size_t start) {
  const size_t old_capacity = PreviousCapacity(c.capacity());
  const size_t slot_size = policy.slot_size;
  size_t total_probe_length = 0;
  const void* hash_fn = policy.hash_fn(c);
  auto hash_slot = policy.hash_slot;
  const size_t seed = c.seed().seed();
  for (size_t old_index = start; old_index < old_capacity; ++old_index) {
    if (old_ctrl[old_index] != ctrl_t::kMarkedForSlowTransfer) {
      continue;
    }
    void* src_slot = SlotAddress(old_slots, old_index, slot_size);
    const size_t hash = hash_slot(hash_fn, src_slot, seed);
    total_probe_length += TransferSlotToNewPosition(
        c, policy, c.control(), src_slot,
        ProbeCapacity(c.capacity_impl()).H1ToOffset(H1(hash)), H2(hash));
  }
  return total_probe_length;
}

// The largest old capacity for which it is guaranteed that all probed elements
// fit in ProbedItemEncoder's local buffer.
// For such tables, `encode_probed_element` is trivial.
constexpr size_t kMaxLocalBufferOldCapacity =
    kProbedElementsBufferSize / sizeof(ProbedItem4Bytes) - 1;
static_assert(IsValidCapacity(kMaxLocalBufferOldCapacity));
constexpr size_t kMaxLocalBufferNewCapacity =
    NextCapacity(kMaxLocalBufferOldCapacity);
static_assert(kMaxLocalBufferNewCapacity <= ProbedItem4Bytes::kMaxNewCapacity);
static_assert(NextCapacity(kMaxLocalBufferNewCapacity) <=
              ProbedItem4Bytes::kMaxNewCapacity);

// Initializes mirrored control bytes after
// transfer_unprobed_elements_to_next_capacity.
void InitializeMirroredControlBytes(ctrl_t* new_ctrl, size_t new_capacity) {
  std::memcpy(new_ctrl + new_capacity + 1, new_ctrl, Group::kWidth - 1);
  new_ctrl[new_capacity] = ctrl_t::kSentinel;
}

// Encodes probed elements into available memory.
// At first, a local (on stack) buffer is used. The size of the buffer is
// kProbedElementsBufferSize bytes.
// When the local buffer is full, we switch to `control_` buffer. We are allowed
// to overwrite `control_` buffer till the `source_offset` byte. In case we have
// no space in `control_` buffer, we fallback to a naive algorithm for all the
// rest of the probed elements. We mark elements as kSentinel in control bytes
// and later process them fully. See ProcessMarkedElements for details. It
// should be extremely rare.
template <typename ProbedItemType,
          // If true, we only use the local buffer and never switch to the
          // control buffer.
          bool kGuaranteedFitToBuffer = false>
class ProbedItemEncoder {
 public:
  using ProbedItem = ProbedItemType;
  ProbedItemEncoder(CommonFields& common,
                    const PolicyFunctions& __restrict policy, ctrl_t* control,
                    void* old_slots)
      : common_(common),
        policy_(policy),
        control_(control),
        old_slots_(old_slots) {}

  void EncodeProbedElement(h2_t h2, size_t source_offset, size_t new_offset) {
    EncodeItem(ProbedItem(h2, source_offset, new_offset));
  }

  // Decodes information about probed elements from all available sources.
  // Finds new position for each element and transfers it to the new slots.
  // Returns the total probe length.
  size_t DecodeAndInsertToTable() const {
    if (pos_ == buffer_) {
      return 0;
    }
    if constexpr (kGuaranteedFitToBuffer) {
      return DecodeAndInsertImpl(common_, policy_, buffer_, pos_, old_slots_);
    }
    size_t total_probe_length = DecodeAndInsertImpl(
        common_, policy_, buffer_,
        local_buffer_full_ ? buffer_ + kBufferSize : pos_, old_slots_);
    if (!local_buffer_full_) {
      return total_probe_length;
    }
    total_probe_length += DecodeAndInsertToTableOverflow();
    return total_probe_length;
  }

 private:
  // Encode item into the best available location.
  void EncodeItem(ProbedItem item) {
    if (ABSL_PREDICT_FALSE(!kGuaranteedFitToBuffer && pos_ >= end_)) {
      return ProcessEncodeWithOverflow(item);
    }
    ABSL_SWISSTABLE_ASSERT(pos_ < end_);
    *pos_ = item;
    ++pos_;
  }

  static ProbedItem* AlignToNextItem(void* ptr) {
    return reinterpret_cast<ProbedItem*>(AlignUpTo(
        reinterpret_cast<uintptr_t>(ptr), alignof(ProbedItem)));
  }

  ProbedItem* OverflowBufferStart() const {
    ABSL_SWISSTABLE_ASSERT(!kGuaranteedFitToBuffer &&
                           "OverflowBufferStart should not be called when "
                           "kGuaranteedFitToBuffer is true.");
    // We reuse GrowthInfo memory as well.
    return AlignToNextItem(
        control_ - MetadataBeforeControlSize(/*has_infoz=*/false,
                                 NextCapacity(kMaxLocalBufferOldCapacity)));
  }

  // Encodes item when previously allocated buffer is full.
  // At first that happens when local buffer is full.
  // We switch from the local buffer to the control buffer.
  // Every time this function is called, the available buffer is extended till
  // `item.source_offset` byte in the control buffer.
  // After the buffer is extended, this function wouldn't be called till the
  // buffer is exhausted.
  //
  // If there's no space in the control buffer, we fallback to naive algorithm
  // and mark probed elements as kMarkedForSlowTransfer in the control buffer.
  // In this case, we will call this function for every subsequent probed
  // element.
  ABSL_ATTRIBUTE_NOINLINE void ProcessEncodeWithOverflow(ProbedItem item) {
    if (!local_buffer_full_) {
      local_buffer_full_ = true;
      pos_ = OverflowBufferStart();
    }
    const size_t source_offset = static_cast<size_t>(item.source_offset);
    // We are in fallback mode so we can't reuse control buffer anymore.
    // Probed elements are marked as kMarkedForSlowTransfer in the control
    // buffer.
    if (ABSL_PREDICT_FALSE(marked_elements_starting_position_ !=
                           kNoMarkedElementsSentinel)) {
      control_[source_offset] = ctrl_t::kMarkedForSlowTransfer;
      return;
    }
    // Refresh the end pointer to the new available position.
    // Invariant: if pos < end, then we have at least sizeof(ProbedItem) bytes
    // to write.
    end_ = control_ + source_offset + 1 - sizeof(ProbedItem);
    if (ABSL_PREDICT_TRUE(pos_ < end_)) {
      *pos_ = item;
      ++pos_;
      return;
    }
    control_[source_offset] = ctrl_t::kMarkedForSlowTransfer;
    marked_elements_starting_position_ = source_offset;
    // Now we will always fall down to `ProcessEncodeWithOverflow`.
    ABSL_SWISSTABLE_ASSERT(pos_ >= end_);
  }

  // Decodes information about probed elements from control buffer and processes
  // marked elements.
  // Finds new position for each element and transfers it to the new slots.
  // Returns the total probe length.
  ABSL_ATTRIBUTE_NOINLINE size_t DecodeAndInsertToTableOverflow() const {
    ABSL_SWISSTABLE_ASSERT(local_buffer_full_ &&
                           "must not be called when local buffer is not full");
    size_t total_probe_length = DecodeAndInsertImpl(
        common_, policy_, OverflowBufferStart(), pos_, old_slots_);
    if (ABSL_PREDICT_TRUE(marked_elements_starting_position_ ==
                          kNoMarkedElementsSentinel)) {
      return total_probe_length;
    }
    total_probe_length +=
        ProcessProbedMarkedElements(common_, policy_, control_, old_slots_,
                                    marked_elements_starting_position_);
    return total_probe_length;
  }

  static constexpr size_t kBufferSize =
      kProbedElementsBufferSize / sizeof(ProbedItem);
  CommonFields& common_;
  const PolicyFunctions& policy_;
  ctrl_t* const control_;
  void* const old_slots_;
  // If local_buffer_full_ is false, then pos_/end_ are in the local buffer,
  // otherwise, they're in the overflow buffer.
  ProbedItem* pos_ = buffer_;
  const void* end_ = buffer_ + kBufferSize;
  size_t marked_elements_starting_position_ = kNoMarkedElementsSentinel;
  bool local_buffer_full_ = false;
  ProbedItem buffer_[kBufferSize];
};

// Grows to next capacity with specified encoder type.
// Encoder is used to store probed elements that are processed later.
// Different encoder is used depending on the capacity of the table.
// Returns total probe length.
template <typename Encoder>
size_t GrowToNextCapacity(CommonFields& common,
                          const PolicyFunctions& __restrict policy,
                          ctrl_t* old_ctrl, void* old_slots,
                          size_t new_capacity) {
  ABSL_SWISSTABLE_ASSERT(common.capacity() == new_capacity);
  ABSL_SWISSTABLE_ASSERT(new_capacity <= Encoder::ProbedItem::kMaxNewCapacity);
  Encoder encoder(common, policy, old_ctrl, old_slots);
  const ProbedElementEncoderRef encode_probed_element{
      &encoder,
      [](void* probed_storage, h2_t h2, size_t source_offset,
         size_t new_offset) {
        auto encoder_ptr = static_cast<Encoder*>(probed_storage);
        encoder_ptr->EncodeProbedElement(h2, source_offset, new_offset);
      },
  };
  policy.transfer_unprobed_elements_to_next_capacity(
      common, old_ctrl, old_slots, PreviousCapacity(new_capacity),
      encode_probed_element);
  InitializeMirroredControlBytes(common.control(), new_capacity);
  return encoder.DecodeAndInsertToTable();
}

// Grows to next capacity for relatively small tables so that even if all
// elements are probed, we don't need to overflow the local buffer.
// Returns total probe length.
size_t GrowToNextCapacityThatFitsInLocalBuffer(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    ctrl_t* old_ctrl, void* old_slots, size_t new_capacity) {
  ABSL_SWISSTABLE_ASSERT(new_capacity <= kMaxLocalBufferNewCapacity);
  return GrowToNextCapacity<
      ProbedItemEncoder<ProbedItem4Bytes, /*kGuaranteedFitToBuffer=*/true>>(
      common, policy, old_ctrl, old_slots, new_capacity);
}

// Grows to next capacity with different encodings. Returns total probe length.
// These functions are useful to simplify profile analysis.
size_t GrowToNextCapacity4BytesEncoder(CommonFields& common,
                                       const PolicyFunctions& __restrict policy,
                                       ctrl_t* old_ctrl, void* old_slots,
                                       size_t new_capacity) {
  return GrowToNextCapacity<ProbedItemEncoder<ProbedItem4Bytes>>(
      common, policy, old_ctrl, old_slots, new_capacity);
}
size_t GrowToNextCapacity8BytesEncoder(CommonFields& common,
                                       const PolicyFunctions& __restrict policy,
                                       ctrl_t* old_ctrl, void* old_slots,
                                       size_t new_capacity) {
  return GrowToNextCapacity<ProbedItemEncoder<ProbedItem8Bytes>>(
      common, policy, old_ctrl, old_slots, new_capacity);
}
size_t GrowToNextCapacity16BytesEncoder(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    ctrl_t* old_ctrl, void* old_slots, size_t new_capacity) {
  return GrowToNextCapacity<ProbedItemEncoder<ProbedItem16Bytes>>(
      common, policy, old_ctrl, old_slots, new_capacity);
}

// Grows to next capacity for tables with relatively large capacity so that we
// can't guarantee that all probed elements fit in the local buffer. Returns
// total probe length.
size_t GrowToNextCapacityOverflowLocalBuffer(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    ctrl_t* old_ctrl, void* old_slots, size_t new_capacity) {
  ABSL_SWISSTABLE_ASSERT(common.capacity() == new_capacity);
  if (ABSL_PREDICT_TRUE(new_capacity <= ProbedItem4Bytes::kMaxNewCapacity)) {
    return GrowToNextCapacity4BytesEncoder(common, policy, old_ctrl, old_slots,
                                           new_capacity);
  }
  if (ABSL_PREDICT_TRUE(new_capacity <= ProbedItem8Bytes::kMaxNewCapacity)) {
    return GrowToNextCapacity8BytesEncoder(common, policy, old_ctrl, old_slots,
                                           new_capacity);
  }
  // 16 bytes encoding supports the maximum swisstable capacity.
  return GrowToNextCapacity16BytesEncoder(common, policy, old_ctrl, old_slots,
                                          new_capacity);
}

// Dispatches to the appropriate `GrowToNextCapacity*` function based on the
// capacity of the table. Returns total probe length.
ABSL_ATTRIBUTE_NOINLINE
size_t GrowToNextCapacityDispatch(CommonFields& common,
                                  const PolicyFunctions& __restrict policy,
                                  ctrl_t* old_ctrl, void* old_slots,
                                  size_t new_capacity) {
  ABSL_SWISSTABLE_ASSERT(common.capacity() == new_capacity);
  if (ABSL_PREDICT_TRUE(new_capacity <= kMaxLocalBufferNewCapacity)) {
    return GrowToNextCapacityThatFitsInLocalBuffer(common, policy, old_ctrl,
                                                   old_slots, new_capacity);
  } else {
    return GrowToNextCapacityOverflowLocalBuffer(common, policy, old_ctrl,
                                                 old_slots, new_capacity);
  }
}

void IncrementSmallSizeNonSoo(CommonFields& common,
                              const AllocPolicy& __restrict policy) {
  ABSL_SWISSTABLE_ASSERT(common.is_small());
  common.increment_size();
  SanitizerUnpoisonMemoryRegion(
      SingleSlotAddress</*kSooEnabled=*/false>(common), policy.slot_size);
}

void* Grow1To3AndPrepareInsert(CommonFields& common,
                               const PolicyFunctions& __restrict policy,
                               EncodedHashKey hasher, HashForKeyFn get_hash,
                               bool has_infoz, void* new_slots) {
  // TODO(b/413062340): Refactor to reuse more code with
  // GrowSooTableToNextCapacityAndPrepareInsert.
  ABSL_SWISSTABLE_ASSERT(common.capacity() == 1);
  ABSL_SWISSTABLE_ASSERT(!common.empty());
  // 1-element tables can't have any blocked elements.
  ABSL_SWISSTABLE_ASSERT(common.blocked_element_count() == 0);
  constexpr size_t kOldCapacity = 1;
  constexpr size_t kNewCapacity = NextCapacity(kOldCapacity);

  if (ABSL_PREDICT_TRUE(!has_infoz)) {
    // When we're sampled, we already have a seed.
    common.generate_new_seed(/*has_infoz=*/false);
  }
  const size_t new_hash = HashForKey(common, hasher, get_hash);
  h2_t new_h2 = H2(new_hash);
  // Seed bits do not overlap H2, so `seed = 0` gives the same `H2(orig_hash)`.
  size_t orig_hash = policy.hash_slot(policy.hash_fn(common),
                                      common.single_non_soo_slot(), /*seed=*/0);
  size_t offset = Resize1To3NewOffset(new_hash);
  ctrl_t* new_ctrl =
      static_cast<ctrl_t*>(new_slots) - NumControlBytes(kNewCapacity);
  InitializeThreeElementsControlBytes(H2(orig_hash), new_h2, offset, new_ctrl);

  // Read `old_slots` and `slot_size` after the hash calls to avoid keeping
  // them live across indirect calls.
  void* old_slots = common.single_non_soo_slot();
  // old_slots == old_ctrl in case of capacity == 1.
  ctrl_t* old_ctrl = static_cast<ctrl_t*>(old_slots);
  common.set_control(new_ctrl);
  const size_t slot_size = policy.slot_size;
  SanitizerPoisonMemoryRegion(new_slots, kNewCapacity * slot_size);

  void* old_element_target = NextSlot(new_slots, slot_size);
  // Compute `new_element_target_slot` before `transfer_n` to free up registers
  // of `new_slots` and `offset`.
  void* new_element_target_slot = SlotAddress(new_slots, offset, slot_size);
  SanitizerUnpoisonMemoryRegion(old_element_target, slot_size);
  TransferN(common, policy, old_element_target, old_slots, 1);
  SanitizerUnpoisonMemoryRegion(new_element_target_slot, slot_size);

  ABSL_SWISSTABLE_ASSERT(common.size() == 1);
  // Group `common` updates together so `inline_data_` is modified in a single
  // load-store sequence.
  common.set_capacity(kNewCapacity);
  common.InitGrowthLeftNoDeleted(kNewCapacity - 2, kNewCapacity);
  common.set_size(2);
  common.maybe_increment_generation_on_insert();

  if (ABSL_PREDICT_FALSE(has_infoz)) {
    ReportSingleGroupTableGrowthToInfoz(common, old_ctrl, new_hash);
  }
  // Deallocate after `ReportSingleGroupTableGrowthToInfoz`, because it reads
  // infoz from old_ctrl.
  DeallocBackingArrayImpl(common, *policy.alloc_policy, kOldCapacity, old_ctrl,
                          slot_size, has_infoz, /*blocked_element_count=*/0);
  return new_element_target_slot;
}

// Grows to next capacity and prepares insert for the given new_hash.
// Returns the offset of the new element.
void* GrowToNextCapacityAndPrepareInsert(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    size_t new_hash, size_t old_capacity) {
  ABSL_SWISSTABLE_ASSERT(common.capacity() == old_capacity);
  ABSL_SWISSTABLE_ASSERT(common.GetGrowthLeftTotalSlow(old_capacity) == 0);
  ABSL_SWISSTABLE_ASSERT(old_capacity > policy.alloc_policy->soo_capacity());
  ABSL_SWISSTABLE_ASSERT(!IsSmallCapacity(old_capacity));
  ABSL_ASSUME(old_capacity > kMaxSmallCapacity);

  const size_t slot_size = policy.slot_size;
  const AllocPolicy& alloc_policy = *policy.alloc_policy;
  // Tables with a non-power-of-two capacity were explicitly reserved/rehashed;
  // grow them by ~1.5x (capped at the maximum valid capacity) instead of
  // doubling.
  const bool is_non_pow2 = !absl::has_single_bit(old_capacity + 1);
  size_t new_capacity;
  if (ABSL_PREDICT_FALSE(is_non_pow2)) {
    const size_t max_capacity =
        SizeToCapacity(MaxValidSize(alloc_policy.key_size, slot_size));
    new_capacity =
        (std::min)(RoundUpToValidCapacity(old_capacity + old_capacity / 2),
                   max_capacity);
  } else {
    new_capacity = NextCapacity(old_capacity);
  }
  if constexpr (sizeof(size_t) >= 8) {
    if (ABSL_PREDICT_FALSE(new_capacity >= kMaxNumPositions)) {
      ABSL_RAW_LOG(FATAL, "Hash table capacity overflow.");
    }
  }
  ABSL_ASSUME(new_capacity > kMaxSmallCapacity);

  const auto [new_ctrl, new_slots] = AllocBackingArrayMaybeSizeReturning(
      common, alloc_policy, new_capacity, slot_size, common.has_infoz(),
      /*blocked_element_count=*/0, /*allow_size_returning_new=*/is_non_pow2);
  // Read old `common` fields after allocation to avoid spilling them across
  // the call.
  ctrl_t* old_ctrl = common.control();
  void* old_slots = common.slot_array(old_capacity);
  size_t old_blocked_element_count = common.blocked_element_count();
  const size_t old_size = common.size();

  // Group all `common` updates together so `inline_data_` is modified in a
  // single load-store sequence.
  common.set_capacity(new_capacity);
  common.set_blocked_element_count_to_zero();
  common.set_control(new_ctrl);
  common.set_size(old_size + 1);
  common.maybe_increment_generation_on_insert();
  ResetGrowthLeft(new_capacity, old_size + 1, common);
  SanitizerPoisonMemoryRegion(new_slots, new_capacity * slot_size);

  h2_t new_h2 = H2(new_hash);
  size_t total_probe_length = 0;
  FindInfo find_info;
  if (ABSL_PREDICT_TRUE(is_single_group(new_capacity))) {
    size_t offset;
    GrowIntoSingleGroupShuffleControlBytes(old_ctrl, old_capacity,
                                           old_blocked_element_count, new_ctrl,
                                           new_capacity);
    // We put the new element either at the beginning or at the end of the
    // table with approximately equal probability.
    offset = H1TopBit(new_hash) ? 0 : new_capacity - 1;

    ABSL_SWISSTABLE_ASSERT(IsEmpty(new_ctrl[offset]));
    SetCtrlInSingleGroupTable(new_capacity, new_ctrl, offset, new_h2,
                              slot_size);
    find_info = FindInfo{offset, 0};
    // Single group tables have all slots full on resize. So we can transfer
    // all slots without checking the control bytes.
    ABSL_SWISSTABLE_ASSERT(old_size + old_blocked_element_count ==
                           old_capacity);
    void* target = NextSlot(new_slots, slot_size);
    SanitizerUnpoisonMemoryRegion(target, old_size * slot_size);
    TransferN(common, policy, target, old_slots, old_size);
  } else {
    if (ABSL_PREDICT_TRUE(new_capacity == NextCapacity(old_capacity))) {
      // GrowToNextCapacityDispatch requires doubling growth.
      total_probe_length = GrowToNextCapacityDispatch(common, policy, old_ctrl,
                                                      old_slots, new_capacity);
    } else {
      // Non-doubling reserved growth can't use GrowToNextCapacityDispatch.
      ResetCtrl(new_capacity, new_ctrl, new_slots, slot_size,
                /*blocked_element_count=*/0);
      total_probe_length = FindNewPositionsAndTransferSlots(
          common, policy, old_ctrl, old_slots, old_capacity, old_size, new_ctrl,
          new_slots);
    }
    find_info = find_first_non_full(new_capacity, new_ctrl, new_hash);
    SetCtrl(new_capacity, new_ctrl, find_info.offset, new_h2, slot_size);
  }
  ABSL_SWISSTABLE_ASSERT(old_capacity > policy.alloc_policy->soo_capacity());

  // Reload `has_infoz` to avoid spilling across the indirect call.
  const bool has_infoz = common.has_infoz();
  if (ABSL_PREDICT_FALSE(has_infoz)) {
    ReportGrowthToInfoz(common, old_ctrl, new_hash, total_probe_length,
                        find_info.probe_length);
  }
  // Deallocate after `ReportGrowthToInfoz`, because it reads infoz from
  // old_ctrl.
  DeallocBackingArrayImpl(common, alloc_policy, old_capacity, old_ctrl,
                          slot_size, has_infoz, old_blocked_element_count);
  return SlotAddress(new_slots, find_info.offset, slot_size);
}

}  // namespace

RawHashSetLayout RawHashSetLayout::CreateForSmallNonSooGrowth(
    size_t size, size_t slot_size, size_t slot_align_mask, bool has_infoz) {
  ABSL_SWISSTABLE_ASSERT(size <= 1);
  // Since OverflowMetadataSizeForCapacity is 0 for capacities 1 and 3, compute
  // metadata_size directly without MetadataBeforeControlSize to avoid its
  // ABSL_PREDICT_FALSE(has_infoz) branch and allow a branchless shift.
  static_assert(OverflowMetadataSizeForCapacity(1) == 0);
  static_assert(OverflowMetadataSizeForCapacity(3) == 0);
  const size_t metadata_size =
      (has_infoz ? sizeof(HashtablezInfoHandle) + sizeof(uint64_t) : 0) +
      NumGenerationBytes();

  static_assert(NumControlBytes(1) == 0);
  const size_t num_control_bytes = size * NumControlBytes(3);
  static_assert(NextCapacity(0) == 1);
  static_assert(NextCapacity(1) == 3);
  const size_t new_capacity = NextCapacity(size);
  const size_t slots_size = new_capacity * slot_size;
  ABSL_SWISSTABLE_ASSERT(metadata_size ==
                         MetadataBeforeControlSize(has_infoz, new_capacity));

  RawHashSetLayout layout(uninitialized_tag_t{});
  layout.slot_offset_ =
      AlignUpToMask(metadata_size + num_control_bytes, slot_align_mask);
  layout.control_offset_ = layout.slot_offset_ - num_control_bytes;
  layout.generation_offset_ = layout.control_offset_ - NumGenerationBytes();
  layout.alloc_size_ = layout.slot_offset_ + slots_size;
  return layout;
}

void* PrepareInsertSmallNonSoo(CommonFields& common,
                               const PolicyFunctions& __restrict policy,
                               EncodedHashKey hasher, HashForKeyFn get_hash) {
  ABSL_SWISSTABLE_ASSERT(common.is_small());
  ABSL_SWISSTABLE_ASSERT(!policy.alloc_policy->soo_enabled);
  const bool is_empty = common.empty_when_small();
  if (common.capacity() == 1 && is_empty) {
    common.maybe_increment_generation_on_insert();
    IncrementSmallSizeNonSoo(common, *policy.alloc_policy);
    // Compute before `RecordInsertMissCold` to avoid reloading `control_`.
    void* res = common.single_non_soo_slot();
    // Call NOINLINE function to move infoz instructions out of line.
    if (common.has_infoz()) {
      ReportInsertMissToInfozAndComputeHash(common, /*probe_length=*/0, hasher,
                                            get_hash);
    }
    return res;
  }

  const size_t size = is_empty ? 0 : 1;
  const size_t slot_size = policy.slot_size;
  const AllocPolicy& alloc_policy = *policy.alloc_policy;
  const size_t slot_align_mask = alloc_policy.slot_align_mask;
  const bool has_infoz =
      is_empty
          ? (alloc_policy.is_hashtablez_enabled && ShouldSampleNextTable())
          : common.has_infoz();
  void* new_slots =
      AllocBackingArray(common, alloc_policy,
                        RawHashSetLayout::CreateForSmallNonSooGrowth(
                            size, slot_size, slot_align_mask, has_infoz))
          .slots;
  if (is_empty) {
    // Growing from 0 to 1 capacity.
    ABSL_SWISSTABLE_ASSERT(common.capacity() == 0);
    constexpr size_t kNewCapacity = 1;
    common.set_capacity(kNewCapacity);
    common.set_control(static_cast<ctrl_t*>(new_slots));

    static_assert(NextCapacity(0) == 1);
    common.set_size(1);
    common.maybe_increment_generation_on_insert();

    if (ABSL_PREDICT_FALSE(has_infoz)) {
      ReportSingleElementTableGrowthToInfozAndForceSample(
          common, alloc_policy, hasher, get_hash);
    }
    return new_slots;
  }
  return Grow1To3AndPrepareInsert(common, policy, hasher, get_hash, has_infoz,
                                  new_slots);
}

namespace {

// Called whenever the table needs to vacate empty slots either by removing
// tombstones via rehash or growth to next capacity.
ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void*
RehashOrGrowToNextCapacityAndPrepareInsert(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    size_t new_hash, size_t cap) {
  ABSL_SWISSTABLE_ASSERT(!common.GetGrowthInfoLowerBound().HasNoDeleted());
  ABSL_SWISSTABLE_ASSERT(common.capacity() == cap);
  ABSL_ASSUME(cap > 0);
  // Do these calculations in 64-bit to avoid overflow.
  if (common.size() * uint64_t{32} <=
      (cap - kMaxBlockedElementsForLargeTables) * uint64_t{25}) {
    // Squash DELETED without growing if there is enough capacity.
    //
    // Rehash in place if the current size is <= 25/32 of capacity.
    // Rationale for such a high factor: 1) DropDeletesWithoutResize() is
    // faster than resize, and 2) it takes quite a bit of work to add
    // tombstones.  In the worst case, seems to take approximately 4
    // insert/erase pairs to create a single tombstone and so if we are
    // rehashing because of tombstones, we can afford to rehash-in-place as
    // long as we are reclaiming at least 1/8 the capacity without doing more
    // than 2X the work.  (Where "work" is defined to be size() for rehashing
    // or rehashing in place, and 1 for an insert or erase.)  But rehashing in
    // place is faster per operation than inserting or even doubling the size
    // of the table, so we actually afford to reclaim even less space from a
    // resize-in-place.  The decision is to rehash in place if we can reclaim
    // at about 1/8th of the usable capacity (specifically 3/28 of the
    // capacity) which means that the total cost of rehashing will be a small
    // fraction of the total work.
    //
    // Here is output of an experiment using the BM_CacheInSteadyState
    // benchmark running the old case (where we rehash-in-place only if we can
    // reclaim at least 7/16*capacity) vs. this code (which rehashes in place
    // if we can recover 3/32*capacity).
    //
    // Note that although in the worst-case number of rehashes jumped up from
    // 15 to 190, but the number of operations per second is almost the same.
    //
    // Abridged output of running BM_CacheInSteadyState benchmark from
    // raw_hash_set_benchmark.   N is the number of insert/erase operations.
    //
    //      | OLD (recover >= 7/16        | NEW (recover >= 3/32)
    // size |    N/s LoadFactor NRehashes |    N/s LoadFactor NRehashes
    //  448 | 145284       0.44        18 | 140118       0.44        19
    //  493 | 152546       0.24        11 | 151417       0.48        28
    //  538 | 151439       0.26        11 | 151152       0.53        38
    //  583 | 151765       0.28        11 | 150572       0.57        50
    //  628 | 150241       0.31        11 | 150853       0.61        66
    //  672 | 149602       0.33        12 | 150110       0.66        90
    //  717 | 149998       0.35        12 | 149531       0.70       129
    //  762 | 149836       0.37        13 | 148559       0.74       190
    //  807 | 149736       0.39        14 | 151107       0.39        14
    //  852 | 150204       0.42        15 | 151019       0.42        15
    return DropDeletesWithoutResizeAndPrepareInsert(common, policy, new_hash,
                                                    cap);
  } else {
    // Otherwise grow the container.
    return GrowToNextCapacityAndPrepareInsert(common, policy, new_hash, cap);
  }
}

// Slow path for PrepareInsertLarge that is called when the table has deleted
// slots or need to be resized or rehashed.
ABSL_ATTRIBUTE_NOINLINE
void* PrepareInsertLargeSlow(CommonFields& common,
                             const PolicyFunctions& __restrict policy,
                             size_t hash) {
  const size_t cap = common.capacity();
  ABSL_ASSUME(cap > kMaxSmallCapacity);
  GrowthInfoLowerBound growth_info_lower_bound =
      common.RebalanceGrowthLeftLowerBound(cap);
  if (ABSL_PREDICT_TRUE(
          growth_info_lower_bound.HasNoGrowthLeftAndNoDeleted())) {
    // Table without deleted slots (>95% cases) that needs to be resized.
    return GrowToNextCapacityAndPrepareInsert(common, policy, hash, cap);
  }
  if (ABSL_PREDICT_FALSE(
          growth_info_lower_bound.HasNoGrowthLeftAndHaveDeleted())) {
    // Table with deleted slots that needs to be rehashed or resized.
    return RehashOrGrowToNextCapacityAndPrepareInsert(common, policy, hash,
                                                      cap);
  }
  // Covers two cases:
  // 1. Table with deleted slots that has space for the inserting element.
  // 2. Table without deleted slots that has space and GrowthInfoView was
  //    rebalanced.
  const size_t slot_size = policy.slot_size;
  ctrl_t* ctrl = common.control();
  FindInfo target = find_first_non_full(cap, ctrl, hash);
  // Read `ctrl` before updating `common` so the updates coalesce.
  common.OverwriteControlAsFull(ctrl[target.offset]);
  common.increment_size();
  common.maybe_increment_generation_on_insert();
  // Compute before `SetCtrl*` to avoid reloading `control_`.
  void* res = SlotAddress(common.slot_array(cap), target.offset, slot_size);
  SetCtrl(cap, ctrl, target.offset, H2(hash), slot_size);
  if (common.has_infoz()) {
    ReportInsertMissToInfoz(common, target.probe_length, hash);
  }
  return res;
}

// Resizes empty non-allocated SOO table to NextCapacity(SooCapacity()),
// forces the table to be sampled and prepares the insert.
// SOO tables need to switch from SOO to heap in order to store the infoz.
// Requires:
//   1. `c.capacity() == SooCapacity()`.
//   2. `c.empty()`.
ABSL_ATTRIBUTE_NOINLINE void*
GrowEmptySooTableToNextCapacityForceSamplingAndPrepareInsert(
    CommonFields& common, const AllocPolicy& __restrict policy,
    EncodedHashKey hasher, HashForKeyFn get_hash) {
  const size_t kNewCapacity = NextCapacity(SooCapacity());
  ResizeEmptyNonAllocatedTableImpl(common, policy, kNewCapacity,
                                   /*blocked_element_count=*/0,
                                   /*force_infoz=*/true);
  common.IncrementSizeAndOverwriteEmptyAsFull();
  common.maybe_increment_generation_on_insert();
  const size_t new_hash = HashForKey(common, hasher, get_hash);
  const size_t slot_size = policy.slot_size;
  // Compute before `SetCtrl*` to avoid reloading `control_`.
  void* res =
      SlotAddress(common.slot_array(kNewCapacity), SooSlotIndex(), slot_size);
  SetCtrlInSingleGroupTable(kNewCapacity, common.control(), SooSlotIndex(),
                            H2(new_hash), slot_size);
  if (common.has_infoz()) {
    ReportInsertMissToInfoz(common, /*probe_length=*/0, new_hash);
  }
  return res;
}

// Returns the number of elements to block for the given capacity and reserved
// size.
size_t BlockedElementCountForReservedTable(size_t capacity,
                                           size_t reserved_size) {
  if (!IsCapacityValidForBlockedElements(capacity) ||
      capacity > kNonPowerOfTwoReserveThreshold) {
    return 0;
  }
  const size_t blocked_elements = CapacityToGrowth(capacity) - reserved_size;
  if (is_single_group(capacity)) {
    // Single group tables never probes, so we can block all the slots.
    return blocked_elements;
  }
  return (std::min)(blocked_elements, kMaxBlockedElementsForLargeTables);
}

void ReserveEmptyNonAllocatedTableWithCapacity(
    CommonFields& common, const AllocPolicy& __restrict alloc_policy,
    size_t new_capacity, size_t new_size, bool allow_size_returning_new) {
  ResizeEmptyNonAllocatedTableImpl(
      common, alloc_policy, new_capacity,
      BlockedElementCountForReservedTable(new_capacity, new_size),
      /*force_infoz=*/false, allow_size_returning_new);
  // This is after resize, to ensure that we have completed the allocation
  // and have potentially sampled the hashtable.
  if (common.has_infoz()) {
    ReportReserveToInfoz(common, new_size);
  }
}

// Resizes empty non-allocated table to the capacity to fit new_size elements.
// Requires:
//   1. `c.capacity() == policy.soo_capacity()`.
//   2. `c.empty()`.
//   3. `new_size > policy.soo_capacity()`.
// The table will be attempted to be sampled.
void ReserveEmptyNonAllocatedTableToFitNewSize(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    size_t new_size) {
  ValidateMaxSize(new_size, policy.alloc_policy->key_size, policy.slot_size);
  ABSL_ASSUME(new_size > 0);
  ReserveEmptyNonAllocatedTableWithCapacity(
      common, *policy.alloc_policy, ReservedSizeToCapacity(new_size), new_size,
      /*allow_size_returning_new=*/true);
}

// Type erased version of raw_hash_set::reserve for tables that have an
// allocated backing array.
//
// Requires:
//   1. `c.capacity() > policy.soo_capacity()` OR `!c.empty()`.
// Reserving already allocated tables is considered to be a rare case.
ABSL_ATTRIBUTE_NOINLINE void ReserveAllocatedTable(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    size_t new_size) {
  ABSL_SWISSTABLE_ASSERT(
      common.capacity() > policy.alloc_policy->soo_capacity() ||
      !common.empty());
  ValidateMaxSize(new_size, policy.alloc_policy->key_size, policy.slot_size);
  ABSL_ASSUME(new_size > 0);
  // TODO(b/382423690): consider using GrowToNextCapacity, when applicable.
  ResizeTableWithSeedChangeImpl(common, policy,
                                ReservedSizeToCapacity(new_size),
                                /*force_sample_soo=*/false,
                                /*allow_size_returning_new=*/true);
  if (common.has_infoz()) {
    ReportReserveToInfoz(common, new_size);
  }
}

// Grows a full SOO table to the next capacity and forces it to be sampled. SOO
// tables need to switch from SOO to heap in order to store the infoz. No-op if
// sampling is disabled or not possible.
void GrowFullSooTableToNextCapacityForceSampling(
    CommonFields& common, const PolicyFunctions& __restrict policy) {
  AssertFullSoo(common, *policy.alloc_policy);
  ResizeTableWithSeedChangeImpl(common, policy, NextCapacity(SooCapacity()),
                                /*force_sample_soo=*/true);
}

}  // namespace

void ResizeAllocatedTableWithSeedChange(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    size_t new_capacity) {
  ABSL_SWISSTABLE_ASSERT(common.capacity() >
                         policy.alloc_policy->soo_capacity());
  ResizeTableWithSeedChangeImpl(common, policy, new_capacity,
                                /*force_sample_soo=*/false);
}

// Resizes a full SOO table to the NextCapacity(SooCapacity()).
template <size_t SooSlotMemcpySize, bool TransferUsesMemcpy>
void* GrowSooTableToNextCapacityAndPrepareInsert(
    CommonFields& common, const PolicyFunctions& __restrict policy,
    EncodedHashKey hasher, HashForKeyFn get_hash, bool force_sampling) {
  AssertSoo(common, *policy.alloc_policy);
  if (ABSL_PREDICT_FALSE(force_sampling)) {
    // The table is empty, it is only used for forced sampling of SOO tables.
    return GrowEmptySooTableToNextCapacityForceSamplingAndPrepareInsert(
        common, *policy.alloc_policy, hasher, get_hash);
  }
  ABSL_SWISSTABLE_ASSERT(common.size() ==
                         policy.alloc_policy->soo_capacity());
  static constexpr size_t kNewCapacity = NextCapacity(SooCapacity());
  // Generate the seed and compute hashes before `AllocBackingArray` so
  // `hasher`, `get_hash`, and `new_ctrl`/`new_slots` do not need to be spilled
  // across calls.
  common.generate_new_seed(/*has_infoz=*/false);
  // Seed bits do not overlap H2; apply `common.seed()` after
  // `AllocBackingArray` so only one hash value stays live across calls.
  const size_t unseeded_new_hash = get_hash(hasher, 0);
  const h2_t soo_slot_h2 = H2(
      policy.hash_slot(policy.hash_fn(common), common.soo_data(), /*seed=*/0));

  // Since the table is not empty, it will not be sampled.
  // The decision to sample was already made during the first insertion.
  //
  // We do not set control and slots in CommonFields yet to avoid overriding
  // SOO data.
  const AllocPolicy& alloc_policy = *policy.alloc_policy;
  const size_t slot_size = policy.slot_size;
  const auto [new_ctrl, new_slots] = AllocBackingArray(
      common, alloc_policy, kNewCapacity, slot_size, /*has_infoz=*/false,
      /*blocked_element_count=*/0);
  // Group `common` updates together after `AllocBackingArray` so `inline_data_`
  // is modified in a single load-store sequence.
  common.set_capacity(kNewCapacity);
  common.InitGrowthLeftNoDeleted(kNewCapacity - 2, kNewCapacity);
  common.set_size(2);
  common.maybe_increment_generation_on_insert();

  const size_t new_hash = unseeded_new_hash ^ common.seed().seed();
  const size_t offset = Resize1To3NewOffset(new_hash);
  InitializeThreeElementsControlBytes(soo_slot_h2, H2(new_hash), offset,
                                      new_ctrl);

  SanitizerPoisonMemoryRegion(new_slots, slot_size * kNewCapacity);
  void* target_slot = SlotAddress(new_slots, SooSlotIndex(), slot_size);
  void* new_slot = SlotAddress(new_slots, offset, slot_size);
  SanitizerUnpoisonMemoryRegion(target_slot, slot_size);
  if constexpr (TransferUsesMemcpy) {
    // Target slot is placed at index 1, but capacity is at
    // minimum 3. So we are allowed to copy at least twice as much
    // memory.
    static_assert(SooSlotIndex() == 1);
    static_assert(SooSlotMemcpySize > 0);
    static_assert(SooSlotMemcpySize <= MaxSooSlotSize());
    ABSL_SWISSTABLE_ASSERT(SooSlotMemcpySize <= 2 * slot_size);
    ABSL_SWISSTABLE_ASSERT(SooSlotMemcpySize >= slot_size);
    void* next_slot = SlotAddress(target_slot, 1, slot_size);
    SanitizerUnpoisonMemoryRegion(next_slot, SooSlotMemcpySize - slot_size);
    std::memcpy(target_slot, common.soo_data(), SooSlotMemcpySize);
    SanitizerPoisonMemoryRegion(next_slot, SooSlotMemcpySize - slot_size);
  } else {
    static_assert(SooSlotMemcpySize == 0);
    ABSL_SWISSTABLE_ASSERT(policy.transfer_n != nullptr);
    policy.transfer_n(&common, target_slot, common.soo_data(), 1);
  }
  common.set_control(new_ctrl);

  // Full SOO table couldn't be sampled. If SOO table is sampled, it would
  // have been resized to the next capacity.
  ABSL_SWISSTABLE_ASSERT(!common.infoz().IsSampled());
  SanitizerUnpoisonMemoryRegion(new_slot, slot_size);
  return new_slot;
}

void Rehash(CommonFields& common, const PolicyFunctions& __restrict policy,
            size_t n) {
  common.AssertNotDebugCapacity();
  const size_t cap = common.capacity();

  // `alloc_policy` is read at each use (rather than once at the top) so that
  // `policy` stays in its argument register for the calls that need it.
  auto clear_backing_array = [&]() {
    ClearBackingArrayNoReuse(common, *policy.alloc_policy);
  };

  const size_t slot_size = policy.slot_size;
  const size_t soo_capacity = policy.alloc_policy->soo_capacity();

  if (n == 0) {
    common.clear_reservation();
    if (cap <= soo_capacity) return;
    if (common.empty()) {
      clear_backing_array();
      return;
    }
    if (common.size() <= soo_capacity) {
      // When the table is already sampled, we keep it sampled.
      if (common.has_infoz()) {
        static constexpr size_t kInitialSampledCapacity =
            NextCapacity(SooCapacity());
        if (cap > kInitialSampledCapacity) {
          ResizeAllocatedTableWithSeedChange(common, policy,
                                             kInitialSampledCapacity);
        }
        // This asserts that we didn't lose sampling coverage in `resize`.
        ABSL_SWISSTABLE_ASSERT(common.has_infoz());
        return;
      }
      // Reducing from large capacity to SOO.
      ABSL_SWISSTABLE_ASSERT(slot_size <= sizeof(HeapOrSoo));
      ABSL_SWISSTABLE_ASSERT(policy.alloc_policy->slot_align_mask <
                             alignof(HeapOrSoo));
      ABSL_SWISSTABLE_ASSERT(!IsSmallCapacity(cap));
      HeapOrSoo tmp_slot;
      size_t begin_offset = FindFirstFullSlot(0, cap, common.control());
      TransferN(common, policy, &tmp_slot,
                SlotAddress(common.slot_array(cap), begin_offset, slot_size),
                1);
      clear_backing_array();
      TransferN(common, policy, common.soo_data(), &tmp_slot, 1);
      common.set_full_soo();
      return;
    }
  }

  const size_t new_capacity = (std::max)(NormalizeReservedCapacity(n),
                                         ReservedSizeToCapacity(common.size()));
  ValidateMaxCapacity(new_capacity, policy.alloc_policy->key_size, slot_size);
  // n == 0 unconditionally rehashes as per the standard.
  if (n == 0 || new_capacity > cap) {
    if (cap == soo_capacity && common.empty()) {
      ResizeEmptyNonAllocatedTableImpl(common, *policy.alloc_policy,
                                       new_capacity,
                                       /*blocked_element_count=*/0,
                                       /*force_infoz=*/false,
                                       /*allow_size_returning_new=*/true);
    } else {
      ResizeTableWithSeedChangeImpl(common, policy, new_capacity,
                                    /*force_sample_soo=*/false,
                                    /*allow_size_returning_new=*/true);
    }
  }
  // This is after resize, to ensure that we have completed the allocation and
  // have potentially sampled the hashtable. Also record when `new_capacity <=
  // cap` so sampled SOO tables report leaving SOO capacity.
  if (common.has_infoz()) {
    ReportReserveToInfoz(common, n);
  }
}

// TODO(b/187512498): make this take advantage of non-power-of-2 capacities.
void ReclaimExcessCapacityImpl(CommonFields& common,
                               const PolicyFunctions& __restrict policy) {
  common.AssertNotDebugCapacity();
  const size_t old_capacity = common.capacity();
  if (!common.empty() && is_single_group(old_capacity)) return;

  const size_t soo_capacity = policy.alloc_policy->soo_capacity();
  const size_t size = common.size();

  // For SOO tables with `size <= soo_capacity`:
  // - Sampled tables keep a heap backing array of `NextCapacity(soo_capacity)`
  //   to preserve Hashtablez sampling and avoid resampling on repeated
  //   insert/erase/reclaim cycles.
  // - Unsampled tables shrink back to inline SOO (`soo_capacity`) via
  //   `Rehash(..., 0)` and mark `soo_has_tried_sampling` so subsequent 0->1
  //   transitions do not resample.
  // For empty non-SOO tables, both sampled and unsampled tables free their
  // backing array (`capacity == 0`) via `Rehash(..., 0)` so sampling stays
  // unbiased.
  // For larger tables (`size > soo_capacity`), keep one capacity doubling tier
  // of growth headroom (`NextCapacity(SizeToCapacity(size))`) so subsequent
  // insertions do not immediately trigger a rehash.
  size_t target_capacity;
  if (size > soo_capacity) {
    target_capacity = NextCapacity(SizeToCapacity(size));
  } else if (soo_capacity > 0 && common.has_infoz()) {
    target_capacity = NextCapacity(soo_capacity);
  } else {
    target_capacity = soo_capacity;
  }
  if (old_capacity <= target_capacity) return;

  if (HashtablezInfoHandle infoz = common.infoz();
      ABSL_PREDICT_FALSE(infoz.IsSampled())) {
    const size_t slot_align_mask = policy.alloc_policy->slot_align_mask;
    const size_t old_bytes =
        RawHashSetLayout(old_capacity, policy.slot_size, slot_align_mask,
                         /*has_infoz=*/true, common.blocked_element_count())
            .alloc_size();
    const size_t new_bytes =
        target_capacity == 0
            ? 0
            : RawHashSetLayout(target_capacity, policy.slot_size,
                               slot_align_mask, /*has_infoz=*/true,
                               /*blocked_element_count=*/0)
                  .alloc_size();
    ABSL_SWISSTABLE_ASSERT(old_bytes > new_bytes);
    infoz.RecordCompaction(old_bytes - new_bytes);
  }
  if (target_capacity <= soo_capacity) {
    Rehash(common, policy, 0);
    if (soo_capacity > 0) {
      common.set_soo_has_tried_sampling();
    }
  } else {
    ResizeAllocatedTableWithSeedChange(common, policy, target_capacity);
  }
  common.clear_reservation();
}

void Copy(CommonFields& common, const PolicyFunctions& __restrict policy,
          const CommonFields& other,
          void (*copy_fn)(void* set, void* dst, const void* src)) {
  other.AssertNotDebugCapacity();
  const size_t size = other.size();
  if (size == 0) return;
  const AllocPolicy& alloc_policy = *policy.alloc_policy;
  const size_t soo_capacity = alloc_policy.soo_capacity();
  const size_t slot_size = policy.slot_size;
  const bool soo_enabled = alloc_policy.soo_enabled;
  if (size == 1) {
    if (soo_enabled) {
      common.set_full_soo();
    } else {
      ReserveEmptyNonAllocatedTableWithCapacity(
          common, alloc_policy, SizeToCapacity(1), 1,
          /*allow_size_returning_new=*/false);
      IncrementSmallSizeNonSoo(common, alloc_policy);
    }
    const size_t other_capacity = other.capacity();
    const void* other_slot =
        other_capacity <= soo_capacity ? other.soo_data()
        : IsSmallCapacity(other_capacity)
            ? other.single_non_soo_slot()
            : SlotAddress(other.slot_array(other_capacity),
                          FindFirstFullSlot(0, other_capacity, other.control()),
                          slot_size);
    copy_fn(&common,
            soo_enabled ? common.soo_data()
                        : SingleSlotAddress</*kSooEnabled=*/false>(common),
            other_slot);

    if (soo_enabled) {
      if (alloc_policy.is_hashtablez_enabled && ShouldSampleNextTable()) {
        GrowFullSooTableToNextCapacityForceSampling(common, policy);
      }
    } else {
      common.infoz().RecordStorageChanged(1, 1);
    }
    return;
  }

  // Copies use power-of-two capacity (`SizeToCapacity`).
  ReserveEmptyNonAllocatedTableWithCapacity(common, alloc_policy,
                                            SizeToCapacity(size), size,
                                            /*allow_size_returning_new=*/false);
  const size_t blocked_element_count = common.blocked_element_count();
  auto infoz = common.infoz();
  const size_t other_cap = other.capacity();
  ABSL_SWISSTABLE_ASSERT(other_cap > soo_capacity);
  const size_t cap = common.capacity();
  ABSL_SWISSTABLE_ASSERT(cap > soo_capacity);
  ABSL_ASSUME(cap > kMaxSmallCapacity);
  size_t offset = cap;
  const void* hash_fn = policy.hash_fn(common);
  auto hasher = policy.hash_slot;
  const size_t seed = common.seed().seed();
  void* target_slot_array = common.slot_array(cap);
  IterateOverFullSlotsImpl(
      other.control(), other.slot_array(other_cap), size, slot_size,
      [&](const ctrl_t*, void* that_slot) {
        // The table is guaranteed to be empty, so we can do faster than
        // a full `insert`.
        const size_t hash = (*hasher)(hash_fn, that_slot, seed);
        ctrl_t* ctrl = common.control();
        FindInfo target = find_first_non_full(cap, ctrl, hash);
        offset = target.offset;
        SetCtrl(cap, ctrl, offset, H2(hash), slot_size);
        infoz.RecordInsertMiss(hash, target.probe_length);
        copy_fn(&common, SlotAddress(target_slot_array, offset, slot_size),
                that_slot);
        common.maybe_increment_generation_on_insert();
      });
  ABSL_SWISSTABLE_ASSERT(common.empty());
  common.set_size(size);
  ResetGrowthLeft(cap, size + blocked_element_count, common);
}

void ReserveTableToFitNewSize(CommonFields& common,
                              const PolicyFunctions& __restrict policy,
                              size_t new_size) {
  common.AssertNotDebugCapacity();
  const AllocPolicy& alloc_policy = *policy.alloc_policy;
  new_size = std::min(new_size,
                      MaxValidSize(alloc_policy.key_size, policy.slot_size));
  common.update_for_reserve(new_size);
  ABSL_SWISSTABLE_ASSERT(new_size > policy.alloc_policy->soo_capacity());
  const size_t cap = common.capacity();
  if (ABSL_PREDICT_TRUE(common.empty() &&
                        cap <= alloc_policy.soo_capacity())) {
    return ReserveEmptyNonAllocatedTableToFitNewSize(common, policy, new_size);
  }

  ABSL_SWISSTABLE_ASSERT(!common.empty() ||
                         cap > policy.alloc_policy->soo_capacity());
  ABSL_SWISSTABLE_ASSERT(cap > 0);
  const size_t max_size_before_growth =
      IsSmallCapacity(cap)
          ? cap
          : common.size() + common.GetGrowthLeftTotalSlow(cap);
  if (new_size <= max_size_before_growth) {
    if (common.has_infoz()) {
      ReportReserveToInfoz(common, new_size);
    }
    return;
  }
  ReserveAllocatedTable(common, policy, new_size);
}

namespace {
void* PrepareInsertLargeImpl(CommonFields& common,
                             const PolicyFunctions& __restrict policy,
                             size_t hash,
                             Group::NonIterableBitMaskType mask_empty,
                             size_t target_group_offset) {
  ABSL_SWISSTABLE_ASSERT(!common.is_small());
  // When there are no deleted slots in the table
  // and growth_left is positive, we can insert at the first
  // empty slot in the probe sequence (target).
  if (ABSL_PREDICT_FALSE(
          !common.GetGrowthInfoLowerBound().HasNoDeletedAndGrowthLeft())) {
    return PrepareInsertLargeSlow(common, policy, hash);
  }
  common.IncrementSizeAndOverwriteEmptyAsFull();
  common.maybe_increment_generation_on_insert();
  const ProbeCapacity probe_capacity(common.capacity_impl());
  const size_t cap = probe_capacity.capacity();
  ABSL_ASSUME(cap > kMaxSmallCapacity);
  target_group_offset =
      probe_capacity.Wrap(target_group_offset + mask_empty.LowestBitSet());
  const size_t slot_size = policy.slot_size;
  // Compute before `SetCtrl` to avoid reloading `control_`.
  void* res =
      SlotAddress(common.slot_array(cap), target_group_offset, slot_size);
  SetCtrl(cap, common.control(), target_group_offset, H2(hash), slot_size);
  // Call NOINLINE function to move infoz instructions out of line.
  if (common.has_infoz()) {
    return ReportInsertMissToInfozAndGetSlot(common, slot_size, hash,
                                             target_group_offset);
  }
  return res;
}
}  // namespace

void* PrepareInsertLarge(CommonFields& common,
                         const PolicyFunctions& __restrict policy, size_t hash,
                         Group::NonIterableBitMaskType mask_empty,
                         size_t target_group_offset) {
  // NOLINTNEXTLINE(misc-static-assert)
  ABSL_SWISSTABLE_ASSERT(!SwisstableGenerationsEnabled());
  return PrepareInsertLargeImpl(common, policy, hash, mask_empty,
                                target_group_offset);
}

void* PrepareInsertLargeGenerationsEnabled(
    CommonFields& common, const PolicyFunctions& __restrict policy, size_t hash,
    Group::NonIterableBitMaskType mask_empty, size_t target_group_offset,
    EncodedHashKey hasher, HashForKeyFn recompute_hash) {
  // NOLINTNEXTLINE(misc-static-assert)
  ABSL_SWISSTABLE_ASSERT(SwisstableGenerationsEnabled());
  const size_t cap = common.capacity();
  const size_t growth_left = common.GetGrowthLeftTotalSlow(cap);
  // As an optimization, we avoid calling ShouldRehashForBugDetection if we
  // will end up rehashing anyways.
  if (growth_left > 0 && common.should_rehash_for_bug_detection_on_insert()) {
    // Move to a different heap allocation in order to detect bugs.
    ResizeAllocatedTableWithSeedChange(common, policy, cap);
    hash = HashForKey(common, hasher, recompute_hash);
    FindInfo target_group;
    std::tie(target_group, mask_empty) =
        find_first_non_full_group(common, hash);
    target_group_offset = target_group.offset;
  }
  return PrepareInsertLargeImpl(common, policy, hash, mask_empty,
                                target_group_offset);
}

namespace {
// Returns true if the following is true
// 1. OptimalMemcpySizeForSooSlotTransfer(left) >
//    OptimalMemcpySizeForSooSlotTransfer(left - 1)
// 2. OptimalMemcpySizeForSooSlotTransfer(left) are equal for all i in [left,
// right].
// This function is used to verify that we have all the possible template
// instantiations for GrowFullSooTableToNextCapacity.
// With this verification the problem may be detected at compile time instead of
// link time.
constexpr bool VerifyOptimalMemcpySizeForSooSlotTransferRange(size_t left,
                                                              size_t right) {
  size_t optimal_size_for_range = OptimalMemcpySizeForSooSlotTransfer(left);
  if (optimal_size_for_range <= OptimalMemcpySizeForSooSlotTransfer(left - 1)) {
    return false;
  }
  for (size_t i = left + 1; i <= right; ++i) {
    if (OptimalMemcpySizeForSooSlotTransfer(i) != optimal_size_for_range) {
      return false;
    }
  }
  return true;
}
}  // namespace

// We need to instantiate ALL possible template combinations because we define
// the function in the cc file.
template void* GrowSooTableToNextCapacityAndPrepareInsert<0, false>(
    CommonFields&, const PolicyFunctions&, EncodedHashKey, HashForKeyFn, bool);
template void* GrowSooTableToNextCapacityAndPrepareInsert<
    OptimalMemcpySizeForSooSlotTransfer(1), true>(CommonFields&,
                                                  const PolicyFunctions&,
                                                  EncodedHashKey, HashForKeyFn,
                                                  bool);

static_assert(VerifyOptimalMemcpySizeForSooSlotTransferRange(2, 3));
template void* GrowSooTableToNextCapacityAndPrepareInsert<
    OptimalMemcpySizeForSooSlotTransfer(3), true>(CommonFields&,
                                                  const PolicyFunctions&,
                                                  EncodedHashKey, HashForKeyFn,
                                                  bool);

#if UINTPTR_MAX == UINT32_MAX
static_assert(MaxSooSlotSize() == 4);
static_assert(VerifyOptimalMemcpySizeForSooSlotTransferRange(2, 4));
#else
static_assert(VerifyOptimalMemcpySizeForSooSlotTransferRange(4, 8));
template void* GrowSooTableToNextCapacityAndPrepareInsert<
    OptimalMemcpySizeForSooSlotTransfer(8), true>(CommonFields&,
                                                  const PolicyFunctions&,
                                                  EncodedHashKey, HashForKeyFn,
                                                  bool);
static_assert(MaxSooSlotSize() == 8);
#endif

template void DeallocateBackingArray<kStandardBackingArrayAlignment,
                                     std::allocator<char>>(void* alloc,
                                                           void* backing_array,
                                                           size_t n);

template void Clear</*kSooEnabled=*/true>(
    CommonFields& c, const AllocPolicy& policy, DestroySlotFn destroy_slot);
template void Clear</*kSooEnabled=*/false>(
    CommonFields& c, const AllocPolicy& policy, DestroySlotFn destroy_slot);

template void Destruct</*kSooEnabled=*/true>(CommonFields& c,
                                             const DtorPolicy& policy,
                                             DeallocBackingArrayFn dealloc,
                                             void* alloc);
template void Destruct</*kSooEnabled=*/true>(CommonFields& c,
                                             const DtorPolicy& policy,
                                             DeallocBackingArrayFn dealloc);
template void Destruct</*kSooEnabled=*/true>(CommonFields& c,
                                             const DtorPolicy& policy);
template void Destruct</*kSooEnabled=*/false>(CommonFields& c,
                                              const DtorPolicy& policy,
                                              DeallocBackingArrayFn dealloc,
                                              void* alloc);
template void Destruct</*kSooEnabled=*/false>(CommonFields& c,
                                              const DtorPolicy& policy,
                                              DeallocBackingArrayFn dealloc);
template void Destruct</*kSooEnabled=*/false>(CommonFields& c,
                                              const DtorPolicy& policy);

// Extern template instantiation for inline functions.
template size_t TryFindNewIndexInWindow(size_t new_offset, size_t old_index,
                                        size_t group_index,
                                        const ctrl_t* new_ctrl,
                                        uint64_t& occupied);
template void AssertIsFull(const ctrl_t* const& ctrl, const void* slot,
                           GenerationType generation,
                           const GenerationType* generation_ptr,
                           const char* operation);
template void AssertIsValidForComparison(const ctrl_t* const& ctrl,
                                         const void* slot,
                                         GenerationType generation,
                                         const GenerationType* generation_ptr);
template bool AreItersFromSameContainer(const ctrl_t* const& ctrl_a,
                                        const ctrl_t* const& ctrl_b,
                                        const void* slot_a, const void* slot_b);
template void AssertSameContainer(const ctrl_t* const& ctrl_a,
                                  const ctrl_t* const& ctrl_b,
                                  const void* slot_a, const void* slot_b,
                                  const GenerationType* generation_ptr_a,
                                  const GenerationType* generation_ptr_b);

}  // namespace container_internal
ABSL_NAMESPACE_END
}  // namespace absl

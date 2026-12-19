// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_LIVE_OBJECT_RANGE_INL_H_
#define V8_HEAP_LIVE_OBJECT_RANGE_INL_H_

#include "src/heap/live-object-range.h"
// Include the non-inl header before the rest of the headers.

#include <optional>

#include "src/base/bits.h"
#include "src/heap/heap.h"
#include "src/heap/normal-page-inl.h"
#include "src/objects/instance-type-inl.h"
#include "src/objects/js-objects-inl.h"
#include "src/objects/map-inl.h"
#include "src/sandbox/check.h"

namespace v8::internal {

template <ConcurrencyMode kConcurrencyMode>
LiveObjectRange<kConcurrencyMode>::iterator::iterator(const NormalPage* page)
    : page_(page),
      cells_(page->marking_bitmap()->cells()),
      current_cell_index_(MarkingBitmap::IndexToCell(
          MarkingBitmap::AddressToIndex(page->area_start()))),
      current_cell_(cells_[current_cell_index_]) {
  Advance();
}

template <ConcurrencyMode kConcurrencyMode>
typename LiveObjectRange<kConcurrencyMode>::iterator&
LiveObjectRange<kConcurrencyMode>::iterator::operator++() {
  Advance();
  return *this;
}

template <ConcurrencyMode kConcurrencyMode>
typename LiveObjectRange<kConcurrencyMode>::iterator
LiveObjectRange<kConcurrencyMode>::iterator::operator++(int) {
  iterator retval = *this;
  ++(*this);
  return retval;
}

template <ConcurrencyMode kConcurrencyMode>
void LiveObjectRange<kConcurrencyMode>::iterator::Advance() {
  current_object_ = {};
  while (current_cell_ == 0) {
    if (++current_cell_index_ >= MarkingBitmap::kCellsCount) return;
    current_cell_ = cells_[current_cell_index_];
  }
  const auto trailing_zeros = base::bits::CountTrailingZeros(current_cell_);
  // Clear the lowest set bit. Interior markbits are never set, so every set
  // bit starts an object and we do not need to skip past its size.
  current_cell_ &= current_cell_ - 1;
  const Address object_address =
      page_->ChunkAddress() + MarkingBitmap::CellToBase(current_cell_index_) +
      trailing_zeros * kTaggedSize;
  current_object_ = HeapObject::FromAddress(object_address);
  const auto [map, size] = ReadMapAndSize(current_object_);
  // Precondition of `LiveObjectRange`: callers do not mark fillers (unlike
  // Scavenger's temporary use of `MarkingBitmap` as an object-start bitmap). A
  // filler of at least `kMinObjectSize` written by in-sandbox corruption stays
  // inside in-sandbox sweeping and evacuation, so this does not need an
  // SBXCHECK. Reading the map's instance type is safe in concurrent mode
  // because `ReadMapAndSize()` loads `map` with acquire semantics (and maps are
  // release-stored or in read-only space).
  DCHECK(!InstanceTypeChecker::IsFreeSpaceOrFiller(map));
  USE(map);
  current_size_ = ALIGN_TO_ALLOCATION_ALIGNMENT(size.value());
  // Every non-filler HeapObject is at least `kMinObjectSizeInTaggedWords`
  // tagged words. In particular, this rejects corrupted zero-sized objects
  // (e.g., a FreeSpace with size 0 or a FixedArray whose length wraps to 0): a
  // 0-byte evacuation succeeds at a full LAB's page boundary, letting slot
  // recording inspect the adjacent chunk's header and race non-atomically on
  // its SlotSet if another worker owns that page.
  constexpr uint32_t kMinObjectSize =
      Heap::kMinObjectSizeInTaggedWords * kTaggedSize;
  SBXCHECK_GE(current_size_, kMinObjectSize);
  CHECK(page_->ContainsLimit(object_address + current_size_));
}

// static
template <ConcurrencyMode kConcurrencyMode>
std::pair<Tagged<Map>, SafeHeapObjectSize>
LiveObjectRange<kConcurrencyMode>::iterator::ReadMapAndSize(
    Tagged<HeapObject> object) {
  if constexpr (kConcurrencyMode == ConcurrencyMode::kSynchronous) {
    Tagged<Map> map = object->map();
    DCHECK(MapWord::IsMapOrForwarded(map));
    return {map, object->SafeSizeFromMap(map)};
  } else {
    Tagged<Map> map = object->map(kAcquireLoad);
    while (true) {
      DCHECK(MapWord::IsMapOrForwarded(map));
      if (!IsJSObjectMap(map)) {
        return {map, object->SafeSizeFromMap(map)};
      }
      if (std::optional<int> raw_size =
              JSObject::TryReadSizeFromMapConcurrently(object, map))
          [[likely]] {
        // Undersized values (including kVariableSizeSentinel == 0) are rejected
        // by SBXCHECK_GE in Advance().
        static_assert(kVariableSizeSentinel == 0);
        DCHECK_NE(*raw_size, kVariableSizeSentinel);
        return {map, SafeHeapObjectSize(static_cast<uint32_t>(*raw_size))};
      }
      map = object->map(kAcquireLoad);
    }
  }
}

template <ConcurrencyMode kConcurrencyMode>
typename LiveObjectRange<kConcurrencyMode>::iterator
LiveObjectRange<kConcurrencyMode>::begin() {
  return iterator(page_);
}

template <ConcurrencyMode kConcurrencyMode>
typename LiveObjectRange<kConcurrencyMode>::iterator
LiveObjectRange<kConcurrencyMode>::end() {
  return iterator();
}

}  // namespace v8::internal

#endif  // V8_HEAP_LIVE_OBJECT_RANGE_INL_H_

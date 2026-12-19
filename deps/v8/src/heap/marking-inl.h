// Copyright 2012 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_MARKING_INL_H_
#define V8_HEAP_MARKING_INL_H_

#include "src/heap/marking.h"
// Include the non-inl header before the rest of the headers.

#include "src/base/hashing.h"
#include "src/heap/heap-layout-inl.h"
#include "src/heap/memory-chunk.h"
#include "src/heap/mutable-page-inl.h"
#include "src/heap/spaces.h"

namespace v8::internal {

inline void MarkingBitmap::ClearCellRange(uint32_t start_cell_index,
                                          uint32_t end_cell_index) {
  for (uint32_t i = start_cell_index; i < end_cell_index; i++) {
    cells()[i] = 0;
  }
}

void MarkingBitmap::Clear() { ClearCellRange(0, kCellsCount); }

inline void MarkingBitmap::ClearUntil(MarkBitIndex end_index) {
  DCHECK_LE(end_index, kLength);
  const CellIndex end_cell_index = IndexToCell(end_index);
  ClearCellRange(0, end_cell_index);
  if (const uint32_t bit = IndexInCell(end_index)) {
    cells()[end_cell_index] &= ~((static_cast<CellType>(1u) << bit) - 1);
  }
}

// static
MarkingBitmap* MarkingBitmap::FromAddress(const Isolate* isolate,
                                          Address address) {
  return MutablePage::FromAddress(isolate, address)->marking_bitmap();
}

// static
MarkBit MarkingBitmap::MarkBitFromAddress(MarkingBitmap* bitmap,
                                          Address address) {
  DCHECK_EQ(bitmap, FromAddress(Isolate::Current(), address));
  const auto index = AddressToIndex(address);
  const auto mask = IndexInCellMask(index);
  MarkBit::CellType* cell = bitmap->cells() + IndexToCell(index);
  return MarkBit(cell, mask);
}

// static
MarkBit MarkingBitmap::MarkBitFromAddress(const Isolate* isolate,
                                          Address address) {
  return MarkBitFromAddress(isolate, FromAddress(isolate, address), address);
}

// static
MarkBit MarkingBitmap::MarkBitFromAddress(const Isolate* isolate,
                                          MarkingBitmap* bitmap,
                                          Address address) {
  DCHECK_EQ(bitmap, FromAddress(isolate, address));
  const auto index = AddressToIndex(address);
  const auto mask = IndexInCellMask(index);
  MarkBit::CellType* cell = bitmap->cells() + IndexToCell(index);
  return MarkBit(cell, mask);
}

// static
constexpr MarkingBitmap::MarkBitIndex MarkingBitmap::AddressToIndex(
    Address address) {
  return MemoryChunk::AddressToOffset(address) >> kTaggedSizeLog2;
}

// static
constexpr MarkingBitmap::MarkBitIndex MarkingBitmap::LimitAddressToIndex(
    Address address) {
  if (MemoryChunk::IsAligned(address)) return kLength;
  return AddressToIndex(address);
}

// static
inline Address MarkingBitmap::FindPreviousValidObject(const NormalPage* page,
                                                      Address maybe_inner_ptr) {
  DCHECK(page->Contains(maybe_inner_ptr));
  const auto* bitmap = page->marking_bitmap();
  const MarkBit::CellType* cells = bitmap->cells();

  // The first actual bit of the bitmap, corresponding to page->area_start(),
  // is at start_index which is somewhere in (not necessarily at the start of)
  // start_cell_index.
  const auto start_index = MarkingBitmap::AddressToIndex(page->area_start());
  const auto start_cell_index = MarkingBitmap::IndexToCell(start_index);
  // We assume that all markbits before start_index are clear:
  // SLOW_DCHECK(bitmap->AllBitsClearInRange(0, start_index));
  // This has already been checked for the entire bitmap before starting marking
  // by MarkCompactCollector::VerifyMarkbitsAreClean.

  const auto index = MarkingBitmap::AddressToIndex(maybe_inner_ptr);
  auto cell_index = MarkingBitmap::IndexToCell(index);
  const auto index_in_cell = MarkingBitmap::IndexInCell(index);
  DCHECK_GT(MarkingBitmap::kBitsPerCell, index_in_cell);
  auto cell = cells[cell_index];

  // Clear the bits corresponding to higher addresses in the cell.
  cell &= ((~static_cast<MarkBit::CellType>(0)) >>
           (MarkingBitmap::kBitsPerCell - index_in_cell - 1));

  // Iterate backwards to find a cell with any set markbit.
  while (cell == 0 && cell_index > start_cell_index) cell = cells[--cell_index];
  if (cell == 0) {
    DCHECK_EQ(start_cell_index, cell_index);
    // We have reached the start of the page.
    return page->area_start();
  }

  // Interior markbits are never set, so the highest set bit in this cell marks
  // an object start.
  const auto leading_zeros = base::bits::CountLeadingZeros(cell);
  const auto bit_index = MarkingBitmap::kBitsPerCell - 1 - leading_zeros;
  const Address result = page->ChunkAddress() +
                         MarkingBitmap::CellToBase(cell_index) +
                         MarkingBitmap::IndexToAddressOffset(bit_index);
  DCHECK_GE(result, page->area_start());
  DCHECK_LE(result, maybe_inner_ptr);
  return result;
}

// static
MarkBit MarkBit::From(const Isolate* isolate, Address address) {
  return MarkingBitmap::MarkBitFromAddress(isolate, address);
}

// static
MarkBit MarkBit::From(const Isolate* isolate, Tagged<HeapObject> heap_object) {
  return MarkingBitmap::MarkBitFromAddress(isolate, heap_object.ptr());
}

// static
std::optional<MarkingHelper::WorklistTarget> MarkingHelper::ShouldMarkObject(
    Heap* heap, Tagged<HeapObject> object) {
  switch (GetLivenessMode(heap, object)) {
    case LivenessMode::kAlwaysLive:
      return {};
    case LivenessMode::kMarkbit:
      return {MarkingHelper::WorklistTarget::kRegular};
  }
  UNREACHABLE();
}

// static
MarkingHelper::LivenessMode MarkingHelper::GetLivenessMode(
    const Heap* heap, Tagged<HeapObject> object) {
  if (HeapLayout::InReadOnlySpace(object)) {
    return MarkingHelper::LivenessMode::kAlwaysLive;
  }
  const auto* chunk = MemoryChunk::FromHeapObject(object);
  if (chunk->IsBlackAllocatedOrWritableShared()) [[unlikely]] {
    if (chunk->IsBlackAllocated()) {
      DCHECK(!chunk->InYoungGeneration());
      return MarkingHelper::LivenessMode::kAlwaysLive;
    }
    DCHECK(chunk->InWritableSharedSpace());
    // Object in shared writable space. Only mark it if the Isolate is owning
    // the shared space.
    if (!Isolate::FromHeap(heap)->is_shared_space_isolate()) {
      return MarkingHelper::LivenessMode::kAlwaysLive;
    }
  }
  return MarkingHelper::LivenessMode::kMarkbit;
}

// static
template <typename MarkingStateT>
bool MarkingHelper::IsMarkedOrAlwaysLive(const Heap* heap,
                                         const MarkingStateT* marking_state,
                                         Tagged<HeapObject> object) {
  return (MarkingHelper::GetLivenessMode(heap, object) ==
          MarkingHelper::LivenessMode::kAlwaysLive) ||
         marking_state->IsMarked(object);
}

// static
template <typename MarkingStateT>
bool MarkingHelper::IsUnmarkedAndNotAlwaysLive(
    const Heap* heap, const MarkingStateT* marking_state,
    Tagged<HeapObject> object) {
  return (MarkingHelper::GetLivenessMode(heap, object) !=
          MarkingHelper::LivenessMode::kAlwaysLive) &&
         marking_state->IsUnmarked(object);
}

// static
template <typename MarkingState>
bool MarkingHelper::TryMarkAndPush(Heap* heap,
                                   MarkingWorklists::Local* marking_worklist,
                                   MarkingState* marking_state,
                                   WorklistTarget target_worklist,
                                   Tagged<HeapObject> object) {
  DCHECK(heap->Contains(object));
  if (marking_state->TryMark(object)) {
    if (V8_LIKELY(target_worklist == WorklistTarget::kRegular)) {
      marking_worklist->Push(object);
    }
    return true;
  }
  return false;
}

V8_INLINE MemoryChunkLiveBytesMap::Entry& MemoryChunkLiveBytesMap::lookup_entry(
    MemoryChunk* chunk) {
  size_t hash = base::hash<MemoryChunk*>()(chunk);
  static_assert(base::bits::IsPowerOfTwo(kTableSize));
  return map_[hash % kTableSize];
}

V8_INLINE void MemoryChunkLiveBytesMap::Increment(const Isolate* isolate,
                                                  MemoryChunk* chunk,
                                                  intptr_t bytes) {
  DCHECK_IMPLIES(V8_COMPRESS_POINTERS_8GB_BOOL,
                 ::IsAligned(bytes, kObjectAlignment8GbHeap));
  Entry& entry = lookup_entry(chunk);
  if (entry.chunk == chunk) [[likely]] {
    entry.live_bytes += bytes;
  } else {
    IncrementSlow(isolate, entry, chunk, bytes);
  }
}

}  // namespace v8::internal

#endif  // V8_HEAP_MARKING_INL_H_

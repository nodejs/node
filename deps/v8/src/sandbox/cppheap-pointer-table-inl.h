// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_SANDBOX_CPPHEAP_POINTER_TABLE_INL_H_
#define V8_SANDBOX_CPPHEAP_POINTER_TABLE_INL_H_

#include "src/sandbox/cppheap-pointer-table.h"
// Include the non-inl header before the rest of the headers.

#include "include/cppgc/internal/caged-heap.h"
#include "src/common/ptr-compr-inl.h"
#include "src/sandbox/compactible-external-entity-table-inl.h"

#ifdef V8_COMPRESS_POINTERS

#if defined(V8_COMPRESS_CPPHEAP_POINTERS) && !defined(CPPGC_CAGED_HEAP)
#error "V8_COMPRESS_CPPHEAP_POINTERS requires CPPGC_CAGED_HEAP"
#endif

namespace v8 {
namespace internal {

// static
CppHeapPointerTableEntry::Payload CppHeapPointerTableEntry::Payload::ForPointer(
    Address value, CppHeapPointerTag tag) {
  DCHECK_NE(tag, CppHeapPointerTag::kFreeEntryTag);
  DCHECK_NE(tag, CppHeapPointerTag::kEvacuationEntryTag);
#ifdef V8_COMPRESS_CPPHEAP_POINTERS
  DCHECK(!value || cppgc::internal::CagedHeapBase::IsWithinCage(
                       reinterpret_cast<const void*>(value)));
  value = cppgc::internal::CagedHeapBase::OffsetFromAddress(
      reinterpret_cast<const void*>(value));
#endif  // V8_COMPRESS_CPPHEAP_POINTERS
  // Top bits must be zero, otherwise we'd lose information when shifting.
  DCHECK_EQ(0, value >> (kBitsPerSystemPointer - kCppHeapPointerPayloadShift));
  return Payload(value, tag);
}

// static
CppHeapPointerTableEntry::Payload
CppHeapPointerTableEntry::Payload::ForEvacuationEntry(Address handle_location) {
#ifdef V8_COMPRESS_CPPHEAP_POINTERS
  DCHECK_EQ(
      V8HeapCompressionScheme::GetPtrComprCageBaseAddress(handle_location),
      V8HeapCompressionScheme::base());
  handle_location = V8HeapCompressionScheme::CompressAny(handle_location);
#endif  // V8_COMPRESS_CPPHEAP_POINTERS
  // Top bits must be zero, otherwise we'd lose information when shifting.
  DCHECK_EQ(0, handle_location >>
                   (kBitsPerSystemPointer - kCppHeapPointerPayloadShift));
  return Payload(handle_location, CppHeapPointerTag::kEvacuationEntryTag);
}

// static
CppHeapPointerTableEntry::Payload
CppHeapPointerTableEntry::Payload::ForFreelistEntry(uint32_t next_entry_index) {
  static_assert(kMaxCppHeapPointers <= std::numeric_limits<uint32_t>::max());
  return Payload(next_entry_index, CppHeapPointerTag::kFreeEntryTag);
}

// static
CppHeapPointerTableEntry::Payload
CppHeapPointerTableEntry::Payload::ForZappedEntry() {
  return Payload(kNullAddress, CppHeapPointerTag::kZappedEntryTag);
}

Address CppHeapPointerTableEntry::Payload::DecodePointer(
    CppHeapPointerTagRange tag_range) const {
  Address ptr = Untag(tag_range);
#ifdef V8_COMPRESS_CPPHEAP_POINTERS
  if (ptr) ptr += cppgc::internal::CagedHeapBase::GetBase();
#endif  // V8_COMPRESS_CPPHEAP_POINTERS
  return ptr;
}

Address
CppHeapPointerTableEntry::Payload::ExtractEvacuationEntryHandleLocation()
    const {
  DCHECK(ContainsEvacuationEntry());
  Address ptr = Base::ExtractEvacuationEntryHandleLocation();
#ifdef V8_COMPRESS_CPPHEAP_POINTERS
  ptr += V8HeapCompressionScheme::base();
#endif  // V8_COMPRESS_CPPHEAP_POINTERS
  return ptr;
}

void CppHeapPointerTableEntry::MakePointerEntry(Address value,
                                                CppHeapPointerTag tag,
                                                bool mark_as_alive) {
  Payload new_payload = Payload::ForPointer(value, tag);
  DCHECK(!new_payload.HasMarkBitSet());
  if (V8_UNLIKELY(mark_as_alive)) {
    new_payload.SetMarkBit();
  }
  payload_.store(new_payload, std::memory_order_release);
}

Address CppHeapPointerTableEntry::GetPointer(
    CppHeapPointerTagRange tag_range) const {
  auto payload = payload_.load(std::memory_order_acquire);
  DCHECK(payload.ContainsPointer());
  return payload.DecodePointer(tag_range);
}

void CppHeapPointerTableEntry::SetPointer(Address value,
                                          CppHeapPointerTag tag) {
  const Payload encoded = Payload::ForPointer(value, tag);
  auto old_payload = payload_.load(std::memory_order_relaxed);
  while (true) {
    DCHECK(old_payload.ContainsPointer());
    Payload new_payload = encoded;
    if (old_payload.HasMarkBitSet()) {
      new_payload.SetMarkBit();
    }
    if (payload_.compare_exchange_weak(old_payload, new_payload,
                                       std::memory_order_release,
                                       std::memory_order_relaxed)) {
      break;
    }
  }
}

bool CppHeapPointerTableEntry::HasPointer(
    CppHeapPointerTagRange tag_range) const {
  auto payload = payload_.load(std::memory_order_relaxed);
  return payload.IsTaggedWithTagIn(tag_range);
}

void CppHeapPointerTableEntry::MakeZappedEntry() {
  payload_.store(Payload::ForZappedEntry(), std::memory_order_relaxed);
}

void CppHeapPointerTableEntry::MakeFreelistEntry(uint32_t next_entry_index) {
  payload_.store(Payload::ForFreelistEntry(next_entry_index),
                 std::memory_order_relaxed);
}

std::optional<uint32_t> CppHeapPointerTableEntry::GetNextFreelistEntryIndex()
    const {
  auto payload = payload_.load(std::memory_order_relaxed);
  return payload.ExtractFreelistLink();
}

bool CppHeapPointerTableEntry::Mark() {
  auto old_payload = payload_.load(std::memory_order_relaxed);
  while (true) {
    DCHECK(old_payload.ContainsPointer());
    if (old_payload.HasMarkBitSet()) {
      return false;
    }
    auto new_payload = old_payload;
    new_payload.SetMarkBit();
    if (payload_.compare_exchange_weak(old_payload, new_payload,
                                       std::memory_order_relaxed)) {
      return true;
    }
  }
}

void CppHeapPointerTableEntry::MakeEvacuationEntry(Address handle_location) {
  payload_.store(Payload::ForEvacuationEntry(handle_location),
                 std::memory_order_relaxed);
}

bool CppHeapPointerTableEntry::HasEvacuationEntry() const {
  auto payload = payload_.load(std::memory_order_relaxed);
  return payload.ContainsEvacuationEntry();
}

void CppHeapPointerTableEntry::Evacuate(CppHeapPointerTableEntry& dest) {
  auto payload = payload_.load(std::memory_order_relaxed);
  // We expect to only evacuate entries containing external pointers.
  DCHECK(payload.ContainsPointer());
  DCHECK(!payload.HasMarkBitSet());

  dest.payload_.store(payload, std::memory_order_relaxed);

  // The destination entry takes ownership of the pointer.
  MakeZappedEntry();
}

Address CppHeapPointerTable::Get(CppHeapPointerHandle handle,
                                 CppHeapPointerTagRange tag_range) const {
  uint32_t index = HandleToIndex(handle);
  DCHECK(index == 0 || at(index).HasPointer(tag_range));
  return at(index).GetPointer(tag_range);
}

void CppHeapPointerTable::Set(CppHeapPointerHandle handle, Address value,
                              CppHeapPointerTag tag) {
  DCHECK_NE(kNullCppHeapPointerHandle, handle);
  uint32_t index = HandleToIndex(handle);
  at(index).SetPointer(value, tag);
}

CppHeapPointerHandle CppHeapPointerTable::AllocateAndInitializeEntry(
    Space* space, Address initial_value, CppHeapPointerTag tag) {
  DCHECK(space->BelongsTo(this));
  uint32_t index = AllocateEntry(space);
  at(index).MakePointerEntry(initial_value, tag, space->allocate_black());

  CppHeapPointerHandle handle = IndexToHandle(index);

  return handle;
}

void CppHeapPointerTable::Mark(Space* space, CppHeapPointerHandle handle,
                               Address handle_location) {
  DCHECK(space->BelongsTo(this));

  // The handle_location must always contain the given handle. Except if the
  // slot is lazily-initialized. In that case, the handle may transition from
  // the null handle to a valid handle. However, in that case the
  // newly-allocated entry will already have been marked as alive during
  // allocation, and so we don't need to do anything here.
#ifdef DEBUG
  CppHeapPointerHandle current_handle = base::AsAtomic32::Acquire_Load(
      reinterpret_cast<CppHeapPointerHandle*>(handle_location));
  DCHECK(handle == kNullCppHeapPointerHandle || handle == current_handle);
#endif

  // If the handle is null, it doesn't have an EPT entry; no mark is needed.
  if (handle == kNullCppHeapPointerHandle) return;

  uint32_t index = HandleToIndex(handle);
  DCHECK(space->Contains(index));

  // Bail out in case the entry was already marked.
  if (!at(index).Mark()) {
    return;
  }

  // If the table is being compacted and the entry is inside the evacuation
  // area, then allocate and set up an evacuation entry for it. Only one such
  // entry must exist for any given `handle_location` which is ensured by
  // properly bailing out on marked entries above.
  MaybeCreateEvacuationEntry(space, index, handle_location);
}

// static
bool CppHeapPointerTable::IsValidHandle(CppHeapPointerHandle handle) {
  uint32_t index = handle >> kCppHeapPointerIndexShift;
  return handle == index << kCppHeapPointerIndexShift;
}

// static
uint32_t CppHeapPointerTable::HandleToIndex(CppHeapPointerHandle handle) {
  DCHECK(IsValidHandle(handle));
  uint32_t index = handle >> kCppHeapPointerIndexShift;
  DCHECK_LE(index, kMaxCppHeapPointers);
  return index;
}

// static
CppHeapPointerHandle CppHeapPointerTable::IndexToHandle(uint32_t index) {
  DCHECK_LE(index, kMaxCppHeapPointers);
  CppHeapPointerHandle handle = index << kCppHeapPointerIndexShift;
  DCHECK_NE(handle, kNullCppHeapPointerHandle);
  return handle;
}

bool CppHeapPointerTable::Contains(Space* space,
                                   CppHeapPointerHandle handle) const {
  DCHECK(space->BelongsTo(this));
  return space->Contains(HandleToIndex(handle));
}

void CppHeapPointerTable::Space::NotifyCppHeapPointerFieldInvalidated(
    Address field_address) {
#ifdef DEBUG
  CppHeapPointerHandle handle = base::AsAtomic32::Acquire_Load(
      reinterpret_cast<CppHeapPointerHandle*>(field_address));
  DCHECK(Contains(HandleToIndex(handle)));
#endif
  AddInvalidatedField(field_address);
}

inline bool ExternalEntityTableCompactionTraits<
    CppHeapPointerTableEntry>::IsValidHandle(Handle handle) {
  return CppHeapPointerTable::IsValidHandle(handle);
}
inline uint32_t ExternalEntityTableCompactionTraits<
    CppHeapPointerTableEntry>::HandleToIndex(Handle handle) {
  return CppHeapPointerTable::HandleToIndex(handle);
}
inline CppHeapPointerHandle ExternalEntityTableCompactionTraits<
    CppHeapPointerTableEntry>::IndexToHandle(uint32_t index) {
  return CppHeapPointerTable::IndexToHandle(index);
}
template <typename Table>
void ExternalEntityTableCompactionTraits<CppHeapPointerTableEntry>::FreeEntry(
    Table* base_table, uint32_t index) {}
template <typename Table>
void ExternalEntityTableCompactionTraits<
    CppHeapPointerTableEntry>::RelocateAuxiliaryEntryData(Table* base_table,
                                                          uint32_t old_index,
                                                          uint32_t new_index) {}

}  // namespace internal
}  // namespace v8

#endif  // V8_COMPRESS_POINTERS

#endif  // V8_SANDBOX_CPPHEAP_POINTER_TABLE_INL_H_

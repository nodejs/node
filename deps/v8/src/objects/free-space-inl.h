// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_OBJECTS_FREE_SPACE_INL_H_
#define V8_OBJECTS_FREE_SPACE_INL_H_

#include "src/objects/free-space.h"
// Include the non-inl header before the rest of the headers.

#include "src/common/code-memory-access-inl.h"
#include "src/execution/isolate.h"
#include "src/heap/heap-write-barrier-inl.h"
#include "src/heap/heap.h"
#include "src/objects/heap-object-inl.h"
#include "src/objects/heap-object-set-map-inl.h"
#include "src/roots/roots-inl.h"

// Has to be the last include (doesn't have include guards):
#include "src/objects/object-macros.h"

namespace v8 {
namespace internal {

int FreeSpace::size(RelaxedLoadTag) const {
  return size_in_tagged_.Relaxed_Load().value() * kTaggedSize;
}

// static
inline void FreeSpace::SetSize(const WritableFreeSpace& writable_free_space,
                               int size, RelaxedStoreTag tag) {
  // For size <= 2 * kTaggedSize, we expect to use one/two pointer filler maps.
  DCHECK_GT(size, 2 * kTaggedSize);
  DCHECK_EQ(size % kTaggedSize, 0);
  writable_free_space
      .WriteHeaderSlot<Smi, offsetof(FreeSpace, size_in_tagged_)>(
          Smi::FromInt(size / kTaggedSize), tag);
}

int FreeSpace::Size() { return size(kRelaxedLoad); }

// static
void FreeSpace::InitializeFiller(Heap* heap,
                                 const WritableFreeSpace& writable_free_space,
                                 ClearFreedMemoryMode clear_memory_mode) {
  int size = writable_free_space.Size();
  if (size == 0) return;
  DCHECK_IMPLIES(
      V8_COMPRESS_POINTERS_8GB_BOOL,
      IsAligned(writable_free_space.Address(), kObjectAlignment8GbHeap));
  DCHECK_IMPLIES(V8_COMPRESS_POINTERS_8GB_BOOL,
                 IsAligned(size, kObjectAlignment8GbHeap));

  // TODO(v8:13070): Filler sizes are irrelevant for 8GB+ heaps. Adding them
  // should be avoided in this mode.
  ReadOnlyRoots roots(heap);
  if (size == kTaggedSize) {
    HeapObject::SetFillerMap(writable_free_space,
                             roots.unchecked_one_pointer_filler_map());
    // Ensure the filler map is properly initialized.
    DCHECK(
        IsMap(HeapObject::FromAddress(writable_free_space.Address())->map()));
  } else if (size == 2 * kTaggedSize) {
    HeapObject::SetFillerMap(writable_free_space,
                             roots.unchecked_two_pointer_filler_map());
    if (clear_memory_mode) {
      writable_free_space.ClearTagged<kTaggedSize>(1);
    }
    // Ensure the filler map is properly initialized.
    DCHECK(
        IsMap(HeapObject::FromAddress(writable_free_space.Address())->map()));
  } else {
    DCHECK_GT(size, 2 * kTaggedSize);
    HeapObject::SetFillerMap(writable_free_space,
                             roots.unchecked_free_space_map());
    FreeSpace::SetSize(writable_free_space, size, kRelaxedStore);
    if (clear_memory_mode) {
      writable_free_space.ClearTagged<2 * kTaggedSize>((size / kTaggedSize) -
                                                       2);
    }

    // During bootstrapping we need to create a free space object before its
    // map is initialized. In this case we cannot access the map yet, as it
    // might be null, or not set up properly yet.
    DCHECK_IMPLIES(
        roots.is_initialized(RootIndex::kFreeSpaceMap),
        IsMap(HeapObject::FromAddress(writable_free_space.Address())->map()));
  }
}

Tagged<FreeSpace> FreeSpace::next() const {
  DCHECK(IsValid(Isolate::Current()->heap()));
  Tagged<FreeSpace> next;
#ifdef V8_EXTERNAL_CODE_SPACE
  intptr_t diff_to_next{next_.Relaxed_Load().value()};
  if (diff_to_next == 0) {
    return {};
  }
  Address next_ptr = ptr() + diff_to_next * kObjectAlignment;
  next = UncheckedCast<FreeSpace>(Tagged<Object>(next_ptr));
#else
  next = next_.Relaxed_Load();
  if (next.is_null()) {
    return {};
  }
#endif  // V8_EXTERNAL_CODE_SPACE
  // A FreeSpace can only point to another FreeSpace object on the same page.
  SBXCHECK_EQ(MemoryChunk::FromAddress(ptr()),
              MemoryChunk::FromAddress(next.ptr()));
  return next;
}

void FreeSpace::SetNext(const Heap* heap,
                        const WritableFreeSpace& writable_free_space,
                        Tagged<FreeSpace> next) {
  DCHECK(IsValid(heap));

#ifdef V8_EXTERNAL_CODE_SPACE
  if (next.is_null()) {
    writable_free_space.WriteHeaderSlot<Smi, offsetof(FreeSpace, next_)>(
        Smi::zero(), kRelaxedStore);
    return;
  }
  intptr_t diff_to_next = next.ptr() - ptr();
  DCHECK(IsAligned(diff_to_next, kObjectAlignment));
  writable_free_space.WriteHeaderSlot<Smi, offsetof(FreeSpace, next_)>(
      Smi::FromIntptr(diff_to_next / kObjectAlignment), kRelaxedStore);
#else
  writable_free_space.WriteHeaderSlot<Object, offsetof(FreeSpace, next_)>(
      next, kRelaxedStore);
#endif  // V8_EXTERNAL_CODE_SPACE
}

bool FreeSpace::IsValid(const Heap* heap) const {
  return heap->IsFreeSpaceValid(this);
}

}  // namespace internal
}  // namespace v8

#include "src/objects/object-macros-undef.h"

#endif  // V8_OBJECTS_FREE_SPACE_INL_H_

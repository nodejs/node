// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_HEAP_LAYOUT_INL_H_
#define V8_HEAP_HEAP_LAYOUT_INL_H_

#include "src/heap/heap-layout.h"
// Include the non-inl header before the rest of the headers.

#include "src/flags/flags.h"
#include "src/heap/base-page-inl.h"
#include "src/heap/memory-chunk-inl.h"
#include "src/objects/casting.h"
#include "src/objects/objects.h"
#include "src/objects/tagged-impl-inl.h"

namespace v8::internal {

// static
bool HeapLayout::InReadOnlySpace(Tagged<HeapObject> object) {
  return MemoryChunk::FromHeapObject(object)->InReadOnlySpace();
}

template <typename T>
bool CastTraits<ReadOnly<T>>::AllowFrom(Tagged<HeapObject> value) {
  return HeapLayout::InReadOnlySpace(value) && CastTraits<T>::AllowFrom(value);
}

// static
bool HeapLayout::InYoungGeneration(const MemoryChunk* chunk) {
  if constexpr (v8_flags.single_generation.value()) {
    return false;
  }
  const bool in_young_generation = chunk->InYoungGeneration();
#ifdef DEBUG
  if (in_young_generation) {
    CheckYoungGenerationConsistency(chunk);
  }
#endif  // DEBUG
  return in_young_generation;
}

// static
bool HeapLayout::InYoungGeneration(Tagged<Object> object) {
  if (object.IsSmi()) {
    return false;
  }
  return InYoungGeneration(Cast<HeapObject>(object));
}

// static
bool HeapLayout::InYoungGeneration(Tagged<MaybeObject> object) {
  Tagged<HeapObject> heap_object;
  return object.GetHeapObject(&heap_object) && InYoungGeneration(heap_object);
}

// static
bool HeapLayout::InYoungGeneration(Tagged<HeapObject> object) {
  return InYoungGeneration(MemoryChunk::FromHeapObject(object));
}

// static
bool HeapLayout::InYoungGeneration(const HeapObject* object) {
  return InYoungGeneration(Tagged<HeapObject>(object));
}

// static
bool HeapLayout::InWritableSharedSpace(Tagged<HeapObject> object) {
  return MemoryChunk::FromHeapObject(object)->InWritableSharedSpace();
}

// static
bool HeapLayout::InAnySharedSpace(Tagged<HeapObject> object) {
  if (HeapLayout::InReadOnlySpace(object)) {
    return true;
  }
  return HeapLayout::InWritableSharedSpace(object);
}

// static
bool TrustedHeapLayout::InCodeSpace(Tagged<HeapObject> object) {
  return BasePage::FromHeapObject(object)->is_executable();
}

// static
bool TrustedHeapLayout::InCodeSpace(const Isolate* isolate,
                                    Tagged<HeapObject> object) {
  return BasePage::FromHeapObject(isolate, object)->is_executable();
}

// static
bool TrustedHeapLayout::InTrustedSpace(Tagged<HeapObject> object) {
  return BasePage::FromHeapObject(object)->is_trusted();
}

// static
bool TrustedHeapLayout::InTrustedSpace(const Isolate* isolate,
                                       Tagged<HeapObject> object) {
  return BasePage::FromHeapObject(isolate, object)->is_trusted();
}

// static
bool TrustedHeapLayout::IsOwnedByAnyHeap(Tagged<HeapObject> object) {
  return MemoryChunk::FromHeapObject(object)->Metadata()->heap();
}

// static
bool TrustedHeapLayout::InBlackAllocatedPage(Tagged<HeapObject> object) {
  return MemoryChunk::FromHeapObject(object)->Metadata()->is_black_allocated();
}

// static
bool TrustedHeapLayout::InYoungGeneration(Tagged<HeapObject> object) {
#ifdef V8_ENABLE_SANDBOX
  if constexpr (v8_flags.single_generation.value()) {
    return false;
  }
  const AllocationSpace owner_identity =
      BasePage::FromHeapObject(object)->owner_identity();
  return owner_identity == NEW_SPACE || owner_identity == NEW_LO_SPACE;
#else
  return HeapLayout::InYoungGeneration(object);
#endif  // V8_ENABLE_SANDBOX
}

// static
bool TrustedHeapLayout::InWritableSharedSpace(Tagged<HeapObject> object) {
  return BasePage::FromHeapObject(object)->is_writable_shared();
}

// static
bool TrustedHeapLayout::InWritableSharedSpace(const Isolate* isolate,
                                              Tagged<HeapObject> object) {
  return BasePage::FromHeapObject(isolate, object)->is_writable_shared();
}

// static
bool TrustedHeapLayout::InAnyLargeSpace(Tagged<HeapObject> object) {
  return BasePage::FromHeapObject(object)->is_large();
}

// static
bool TrustedHeapLayout::InAnyLargeSpace(const Isolate* isolate,
                                        Tagged<HeapObject> object) {
  return BasePage::FromHeapObject(isolate, object)->is_large();
}

}  // namespace v8::internal

#endif  // V8_HEAP_HEAP_LAYOUT_INL_H_

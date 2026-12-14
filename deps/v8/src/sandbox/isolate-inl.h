// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_SANDBOX_ISOLATE_INL_H_
#define V8_SANDBOX_ISOLATE_INL_H_

#include "src/sandbox/isolate.h"
// Include the non-inl header before the rest of the headers.

#include "src/execution/isolate.h"
#include "src/heap/heap-layout-inl.h"
#include "src/objects/heap-object.h"
#include "src/sandbox/external-pointer-table-inl.h"
#include "src/sandbox/trusted-pointer-tag.h"

namespace v8::internal {

#ifdef V8_COMPRESS_POINTERS

ExternalPointerTable& IsolateForSandbox::GetExternalPointerTableFor(
    ExternalPointerTagRange tag_range) {
  IsolateForPointerCompression isolate(isolate_);
  return isolate.GetExternalPointerTableFor(tag_range);
}

ExternalPointerTable::Space* IsolateForSandbox::GetExternalPointerTableSpaceFor(
    ExternalPointerTagRange tag_range, Address host) {
  IsolateForPointerCompression isolate(isolate_);
  return isolate.GetExternalPointerTableSpaceFor(tag_range, host);
}

JSDispatchTable& IsolateForSandbox::GetJSDispatchTable() {
  return isolate_->js_dispatch_table();
}

#ifdef V8_ENABLE_SANDBOX
TrustedPointerTable& IsolateForSandbox::GetTrustedPointerTableFor(
    TrustedPointerTagRange tag_range) {
  return IsSharedTrustedPointerType(tag_range)
             ? isolate_->shared_trusted_pointer_table()
             : isolate_->trusted_pointer_table();
}

TrustedPointerTable::Space* IsolateForSandbox::GetTrustedPointerTableSpaceFor(
    TrustedPointerTagRange tag_range, Address host) {
  if (V8_UNLIKELY(IsSharedTrustedPointerType(tag_range))) {
    DCHECK(!ReadOnlyHeap::Contains(host));
    return isolate_->shared_trusted_pointer_space();
  }

  if (V8_UNLIKELY(ReadOnlyHeap::Contains(host))) {
    return isolate_->heap()->read_only_trusted_pointer_space();
  }

  return isolate_->heap()->trusted_pointer_space();
}
#endif  // V8_ENABLE_SANDBOX

ExternalPointerTag IsolateForSandbox::GetExternalPointerTableTagFor(
    Tagged<HeapObject> witness, ExternalPointerHandle handle) {
  if (HeapLayout::InWritableSharedSpace(witness)) {
    return isolate_->shared_external_pointer_table().GetTag(handle);
  } else {
    return isolate_->external_pointer_table().GetTag(handle);
  }
}

bool IsolateForSandbox::SharesPointerTablesWith(IsolateForSandbox other) const {
  return
#ifdef V8_ENABLE_SANDBOX
      &isolate_->shared_trusted_pointer_table() ==
          &other.isolate_->shared_trusted_pointer_table() &&
#endif  // V8_ENABLE_SANDBOX
      &isolate_->shared_external_pointer_table() ==
          &other.isolate_->shared_external_pointer_table() &&
      isolate_->shared_external_pointer_space() ==
          other.isolate_->shared_external_pointer_space();
}

V8_INLINE IsolateForSandbox GetCurrentIsolateForSandbox() {
  return Isolate::Current();
}

ExternalPointerTable& IsolateForPointerCompression::GetExternalPointerTableFor(
    ExternalPointerTagRange tag_range) {
  DCHECK(!tag_range.IsEmpty());
  return IsSharedExternalPointerType(tag_range)
             ? isolate_->shared_external_pointer_table()
             : isolate_->external_pointer_table();
}

ExternalPointerTable::Space*
IsolateForPointerCompression::GetExternalPointerTableSpaceFor(
    ExternalPointerTagRange tag_range, Address host) {
  DCHECK(!tag_range.IsEmpty());

  if (V8_UNLIKELY(IsSharedExternalPointerType(tag_range))) {
    DCHECK(!ReadOnlyHeap::Contains(host));
    return isolate_->shared_external_pointer_space();
  }

  if (V8_UNLIKELY(IsMaybeReadOnlyExternalPointerType(tag_range) &&
                  ReadOnlyHeap::Contains(host))) {
    return isolate_->heap()->read_only_external_pointer_space();
  }
  DCHECK(!ReadOnlyHeap::Contains(host));

  if (TrustedHeapLayout::InYoungGeneration(HeapObject::FromAddress(host))) {
    return isolate_->heap()->young_external_pointer_space();
  }

  return isolate_->heap()->old_external_pointer_space();
}

CppHeapPointerTable& IsolateForPointerCompression::GetCppHeapPointerTable() {
  return isolate_->cpp_heap_pointer_table();
}

CppHeapPointerTable::Space*
IsolateForPointerCompression::GetCppHeapPointerTableSpace() {
  return isolate_->heap()->cpp_heap_pointer_space();
}

#endif  // V8_COMPRESS_POINTERS

}  // namespace v8::internal

#endif  // V8_SANDBOX_ISOLATE_INL_H_

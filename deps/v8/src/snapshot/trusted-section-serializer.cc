// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/snapshot/trusted-section-serializer.h"

#include <algorithm>

#include "src/base/numerics/safe_conversions.h"
#include "src/builtins/builtins.h"
#include "src/handles/global-handles-inl.h"
#include "src/objects/objects-inl.h"
#include "src/sandbox/check.h"
#include "src/sandbox/sandbox.h"

namespace v8 {
namespace internal {

TrustedSectionSerializer::TrustedSectionSerializer(
    Isolate* isolate, Serializer* untrusted_serializer)
    : Serializer(isolate, untrusted_serializer->flags_),
      untrusted_serializer_(untrusted_serializer),
      exports_(isolate->heap()),
      export_queue_(isolate->heap()) {}

uint32_t TrustedSectionSerializer::Export(Tagged<HeapObject> obj) {
  DCHECK(!exports_serialized_);
  SBXCHECK(OutsideSandbox(obj.address()));
  int index;
  if (!exports_.LookupOrInsert(obj, &index)) export_queue_.Enqueue(obj);
  return base::checked_cast<uint32_t>(index);
}

uint32_t TrustedSectionSerializer::AddExternalReference(
    ExternalReferenceEncoder::Value reference, ExternalPointerTag tag) {
  external_references_.emplace_back(
      EncodedExternalPointer{.index = reference.index(),
                             .tag = tag,
                             .is_api_reference = reference.is_from_api()});
  return base::checked_cast<uint32_t>(external_references_.size() - 1);
}

uint32_t TrustedSectionSerializer::AddCppHeapPointer(
    ExternalReferenceEncoder::Value reference, CppHeapPointerTag tag) {
  external_references_.emplace_back(
      EncodedCppHeapPointer{.index = reference.index(),
                            .tag = tag,
                            .is_api_reference = reference.is_from_api()});
  return base::checked_cast<uint32_t>(external_references_.size() - 1);
}

uint32_t TrustedSectionSerializer::AddJSDispatchEntry(JSDispatchHandle handle) {
  auto [it, inserted] = dispatch_entry_indices_.try_emplace(
      handle, base::checked_cast<uint32_t>(external_references_.size()));
  if (inserted) {
    JSDispatchTable& jdt = isolate()->js_dispatch_table();
    Tagged<Code> code = jdt.GetCode(handle);
    SBXCHECK(code->is_builtin());
    external_references_.emplace_back(EncodedJSDispatchEntry{
        .builtin = base::checked_cast<uint16_t>(code->builtin_id()),
        .parameter_count = jdt.GetParameterCount(handle)});
  }
  return it->second;
}

void TrustedSectionSerializer::SerializeExports() {
  DCHECK(!exports_serialized_);
  if (v8_flags.trace_serializer) {
    PrintF("Serializing trusted exports\n");
  }
  // Serializing an export can add untrusted objects to the untrusted section,
  // and those can export more trusted objects. Export() appends them to the
  // queue, so keep going until it is drained.
  while (!export_queue_.empty()) {
    HandleScope scope(isolate());
    Handle<HeapObject> obj = handle(export_queue_.Dequeue(), isolate());
    SerializeObject(obj, SlotType::kAnySlot);
  }
  CHECK(deferred_objects_empty());
  sink_.Put(kSynchronize, "EndOfTrustedExports");
  OptimizeBackReferences();
#ifdef DEBUG
  exports_serialized_ = true;
#endif
}

void TrustedSectionSerializer::FinishSection(
    const SnapshotByteSink& trailing_data) {
  DCHECK(exports_serialized_);
  DCHECK(export_queue_.empty());
  sink_.Append(trailing_data);
  // The external references are read before the untrusted section, so they
  // precede Payload() in the trusted section, which is padded as a whole.
  if (!external_references_.empty()) {
    static constexpr size_t kEstimatedBytesPerExternalRef = 4;
    external_references_sink_.Reserve(4 + external_references_.size() *
                                              kEstimatedBytesPerExternalRef);
  }
  external_references_sink_.PutUint30(
      base::checked_cast<uint32_t>(external_references_.size()),
      "ExternalReferenceCount");
  for (const EncodedExternalReference& entry : external_references_) {
    switch (entry.tag()) {
      case ExternalReferenceKind::kExternalPointer: {
        const EncodedExternalPointer& pointer =
            entry.get<ExternalReferenceKind::kExternalPointer>();
        static_assert(kLastExternalPointerTag <= kMaxUInt8);
        uint8_t header = ExternalRefKindBits::encode(
                             ExternalReferenceKind::kExternalPointer) |
                         ExternalRefIsApiBits::encode(pointer.is_api_reference);
        external_references_sink_.Put(header, "ExternalPointerHeader");
        external_references_sink_.Put(base::checked_cast<uint8_t>(pointer.tag),
                                      "ExternalPointerTag");
        external_references_sink_.PutUint30(pointer.index,
                                            "ExternalPointerIndex");
        break;
      }
      case ExternalReferenceKind::kCppHeapPointer: {
        const EncodedCppHeapPointer& pointer =
            entry.get<ExternalReferenceKind::kCppHeapPointer>();
        uint8_t header = ExternalRefKindBits::encode(
                             ExternalReferenceKind::kCppHeapPointer) |
                         ExternalRefIsApiBits::encode(pointer.is_api_reference);
        external_references_sink_.Put(header, "CppHeapPointerHeader");
        external_references_sink_.PutUint30(static_cast<uint32_t>(pointer.tag),
                                            "CppHeapPointerTag");
        external_references_sink_.PutUint30(pointer.index,
                                            "CppHeapPointerIndex");
        break;
      }
      case ExternalReferenceKind::kJSDispatch: {
        const EncodedJSDispatchEntry& dispatch =
            entry.get<ExternalReferenceKind::kJSDispatch>();
        static_assert(Builtins::kBuiltinCount <=
                      JSDispatchBuiltinBits::kMax + 1);
        uint16_t inline_params =
            std::min(dispatch.parameter_count, kJSDispatchParamEscape);
        uint16_t packed =
            JSDispatchKindBits::encode(ExternalReferenceKind::kJSDispatch) |
            JSDispatchParamCountBits::encode(inline_params) |
            JSDispatchBuiltinBits::encode(dispatch.builtin);
        external_references_sink_.Put(static_cast<uint8_t>(packed & 0xFF),
                                      "JSDispatchLo");
        external_references_sink_.Put(static_cast<uint8_t>(packed >> 8),
                                      "JSDispatchHi");
        if (inline_params == kJSDispatchParamEscape) {
          external_references_sink_.PutUint30(dispatch.parameter_count,
                                              "JSDispatchParamCount");
        }
        break;
      }
    }
  }
  Pad(base::checked_cast<int>(external_references_sink_.Position()));
}

bool TrustedSectionSerializer::SerializeUntrustedReference(
    Handle<HeapObject> obj) {
  if (V8_ENABLE_SANDBOX_BOOL && OutsideSandbox(obj->address())) return false;
  const SerializerReference* reference =
      untrusted_serializer_->reference_map()->LookupReference(*obj);
  if (reference == nullptr) {
    untrusted_serializer_->SerializeObject(obj, SlotType::kAnySlot);
    if (!untrusted_serializer_->deferred_objects_empty()) {
      untrusted_serializer_->sink_.Put(kDeferredObjects, "DeferredObjects");
      untrusted_serializer_->SerializeDeferredObjects();
    }
    if (v8_flags.trace_serializer) {
      PrintF(" Encoding next untrusted root: ");
      ShortPrint(*obj);
      PrintF("\n");
    }
    sink_.Put(kNextUntrustedRoot, "NextUntrustedRoot");
    return true;
  }
  if (v8_flags.trace_serializer) {
    PrintF(" Encoding untrusted reference to: ");
    ShortPrint(*obj);
    PrintF("\n");
  }
  if (reference->is_attached_reference()) {
    PutAttachedReference(*reference);
  } else {
    sink_.Put(kUntrustedRef, "UntrustedRef");
    sink_.PutUint30(reference->back_ref_index(), "UntrustedRefIndex");
  }
  return true;
}

void TrustedSectionSerializer::SerializeObjectImpl(Handle<HeapObject> obj,
                                                   SlotType slot_type) {
  {
    DisallowGarbageCollection no_gc;
    Tagged<HeapObject> raw = *obj;
    if (untrusted_serializer_->IsRootAndHasBeenSerialized(raw) &&
        SerializeRoot(raw)) {
      return;
    }
    if (SerializeReadOnlyObjectReference(raw, &sink_)) return;
    if (untrusted_serializer_->SerializeUsingObjectCache(&sink_, obj)) return;
    if (SerializeUntrustedReference(obj)) return;
    if (SerializeBackReference(raw)) return;
#ifdef DEBUG
    DCHECK(!untrusted_serializer_->ReferenceMapContains(obj));
    if (IsExposedTrustedObject(raw) &&
        !allow_serializing_all_trusted_objects()) {
      int index;
      DCHECK(exports_.Lookup(raw, &index));
      DCHECK_GE(index, 0);
    }
#endif
  }
  ObjectSerializer serializer(this, obj, &sink_);
  serializer.Serialize(slot_type);
}

}  // namespace internal
}  // namespace v8

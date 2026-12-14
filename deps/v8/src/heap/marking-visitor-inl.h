// Copyright 2019 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_MARKING_VISITOR_INL_H_
#define V8_HEAP_MARKING_VISITOR_INL_H_

#include "src/heap/marking-visitor.h"
// Include the non-inl header before the rest of the headers.

#include "src/common/globals.h"
#include "src/heap/ephemeron-remembered-set.h"
#include "src/heap/heap-layout-inl.h"
#include "src/heap/heap-visitor-inl.h"
#include "src/heap/heap-visitor.h"
#include "src/heap/marking-progress-tracker.h"
#include "src/heap/marking-state-inl.h"
#include "src/heap/marking-worklist-inl.h"
#include "src/heap/marking.h"
#include "src/heap/memory-chunk-layout.h"
#include "src/heap/spaces.h"
#include "src/objects/casting.h"
#include "src/objects/compressed-slots.h"
#include "src/objects/descriptor-array.h"
#include "src/objects/heap-object-field-inl.h"
#include "src/objects/heap-object.h"
#include "src/objects/js-objects.h"
#include "src/objects/objects.h"
#include "src/objects/property-details.h"
#include "src/objects/slots.h"
#include "src/objects/smi.h"
#include "src/objects/string.h"
#include "src/sandbox/check.h"
#include "src/sandbox/external-pointer-inl.h"
#include "src/sandbox/js-dispatch-table-inl.h"
#include "src/sandbox/trusted-pointer-tag.h"

// Has to be the last include (doesn't have include guards):
#include "src/objects/object-macros.h"

namespace v8 {
namespace internal {

// ===========================================================================
// Visiting strong and weak pointers =========================================
// ===========================================================================

template <typename ConcreteVisitor>
bool MarkingVisitorBase<ConcreteVisitor>::MarkObject(
    Tagged<HeapObject> retainer, Tagged<HeapObject> object,
    MarkingHelper::WorklistTarget target_worklist) {
  DCHECK(heap_->Contains(object));
  SynchronizePageAccess(object);
  concrete_visitor()->AddStrongReferenceForReferenceSummarizer(retainer,
                                                               object);
  return MarkingHelper::TryMarkAndPush(heap_, local_marking_worklists_,
                                       concrete_visitor()->marking_state(),
                                       target_worklist, object);
}

template <typename ConcreteVisitor>
template <typename THeapObjectSlot>
void MarkingVisitorBase<ConcreteVisitor>::ProcessStrongHeapObjectImpl(
    Tagged<HeapObject> host, MemoryChunk* host_chunk, bool record_slots,
    THeapObjectSlot slot, Tagged<HeapObject> heap_object) {
  // The general sequence for making sure that only published objects are
  // accessed for marking is as follows:
  // 0. Smi check and HeapObject cast (done by the caller of this method)
  // 1. Synchronizing page access for TSAN builds. Regular builds use a full
  //    fence which is unknown to TSAN though. See
  //    `MemoryChunk::InitializationMemoryFence()`.
  // 2. At this point page flags are consistent and can be checked.
  //    `MarkingHelper::ShouldMarkObject()` bails out for objects in RO space or
  //    on black-allocated pages. This is important as objects on
  //    black-allocated pages may show up in the marker without being properly
  //    published by just using non-publishing setters and write barriers.
  // 3. At this point the object may be looked at for processing or e.g. casts
  //    that actually check instance types.
  SynchronizePageAccess(heap_object);
  const auto target_worklist =
      MarkingHelper::ShouldMarkObject(heap_, heap_object);
  if (!target_worklist) {
    return;
  }
  MarkObject(host, heap_object, target_worklist.value());
  if (record_slots) {
    concrete_visitor()->RecordSlot(host_chunk, slot, heap_object);
  }
}

template <typename ConcreteVisitor>
template <typename THeapObjectSlot>
void MarkingVisitorBase<ConcreteVisitor>::ProcessStrongHeapObject(
    Tagged<HeapObject> host, THeapObjectSlot slot,
    Tagged<HeapObject> heap_object) {
  MemoryChunk* const host_chunk = MemoryChunk::FromHeapObject(host);
  ProcessStrongHeapObjectImpl<THeapObjectSlot>(
      host, host_chunk, !host_chunk->ShouldSkipEvacuationSlotRecording(), slot,
      heap_object);
}

// static
template <typename ConcreteVisitor>
V8_INLINE bool
MarkingVisitorBase<ConcreteVisitor>::MayHaveNonTrivialWeakReferences(
    Tagged<HeapObject> host) {
  Tagged<Map> map = host->map(kAcquireLoad);
  return InstanceTypeChecker::IsMap(map) ||
         InstanceTypeChecker::IsTransitionArray(map) ||
         InstanceTypeChecker::IsDescriptorArray(map);
}

// class template arguments
template <typename ConcreteVisitor>
// method template arguments
template <typename THeapObjectSlot>
void MarkingVisitorBase<ConcreteVisitor>::ProcessWeakHeapObject(
    Tagged<HeapObject> host, THeapObjectSlot slot,
    Tagged<HeapObject> heap_object) {
  SynchronizePageAccess(heap_object);
  concrete_visitor()->AddWeakReferenceForReferenceSummarizer(host, heap_object);
  const auto target_worklist =
      MarkingHelper::ShouldMarkObject(heap_, heap_object);
  if (!target_worklist) {
    return;
  }
  if (concrete_visitor()->marking_state()->IsMarked(heap_object)) {
    // Weak references with live values are directly processed here to
    // reduce the processing time of weak cells during the main GC
    // pause.
    concrete_visitor()->RecordSlot(host, slot, heap_object);
  } else {
    // If we do not know about liveness of the value, we have to process
    // the reference when we know the liveness of the whole transitive
    // closure.
    // Distinguish trivial cases (not involving custom weakness) from
    // potentially non-trivial ones (Map, TransitionArray, DescriptorArray
    // hosts). Do not dereference `heap_object` here during concurrent marking
    // because it lacks synchronization or in-construction bailouts.
    if constexpr (SlotHoldsTrustedPointerV<THeapObjectSlot>) {
      local_weak_objects_->weak_references_trusted_local.Push(
          TrustedObjectAndSlot{host, slot});
    } else if (MayHaveNonTrivialWeakReferences(host)) [[unlikely]] {
      local_weak_objects_->weak_references_non_trivial_local.Push(
          HeapObjectAndSlot{host, slot});
    } else {
      local_weak_objects_->weak_references_trivial_local.Push(
          HeapObjectAndSlot{host, slot});
    }
  }
}

// class template arguments
template <typename ConcreteVisitor>
// method template arguments
template <typename TSlot>
void MarkingVisitorBase<ConcreteVisitor>::VisitPointersImpl(
    Tagged<HeapObject> host, TSlot start, TSlot end) {
  if (start >= end) return;
  using THeapObjectSlot = typename TSlot::THeapObjectSlot;
  MemoryChunk* const host_chunk = MemoryChunk::FromHeapObject(host);
  const bool record_slots = !host_chunk->ShouldSkipEvacuationSlotRecording();

  for (TSlot slot = start; slot < end; ++slot) {
    typename TSlot::TObject object;
    if constexpr (SlotHoldsTrustedPointerV<TSlot>) {
      // The fast check doesn't support the trusted cage, so skip it.
      object = slot.Relaxed_Load();
    } else {
      const std::optional<Tagged<Object>> optional_object =
          this->GetObjectFilterReadOnlyAndSmiFast(slot);
      if (!optional_object) {
        continue;
      }
      object = *optional_object;
    }
    Tagged<HeapObject> heap_object;
    if (object.GetHeapObjectIfStrong(&heap_object)) {
      // If the reference changes concurrently from strong to weak, the write
      // barrier will treat the weak reference as strong, so we won't miss the
      // weak reference.
      ProcessStrongHeapObjectImpl<THeapObjectSlot>(
          host, host_chunk, record_slots, THeapObjectSlot(slot), heap_object);
    } else if (TSlot::kCanBeWeak && object.GetHeapObjectIfWeak(&heap_object)) {
      ProcessWeakHeapObject(host, THeapObjectSlot(slot), heap_object);
    }
  }
}

// class template arguments
template <typename ConcreteVisitor>
// method template arguments
template <typename TSlot>
void MarkingVisitorBase<ConcreteVisitor>::VisitStrongPointerImpl(
    Tagged<HeapObject> host, TSlot slot) {
  static_assert(!TSlot::kCanBeWeak);
  using THeapObjectSlot = typename TSlot::THeapObjectSlot;
  typename TSlot::TObject object = slot.Relaxed_Load();
  Tagged<HeapObject> heap_object;
  if (object.GetHeapObject(&heap_object)) {
    ProcessStrongHeapObject(host, THeapObjectSlot(slot), heap_object);
  }
}

template <typename ConcreteVisitor>
void MarkingVisitorBase<ConcreteVisitor>::VisitEmbeddedPointer(
    Tagged<InstructionStream> host, RelocInfo* rinfo) {
  DCHECK(RelocInfo::IsEmbeddedObjectMode(rinfo->rmode()));
  Tagged<HeapObject> object = rinfo->target_object();
  const auto target_worklist = MarkingHelper::ShouldMarkObject(heap_, object);
  if (!target_worklist) {
    return;
  }

  if (!concrete_visitor()->marking_state()->IsMarked(object)) {
    Tagged<Code> code = UncheckedCast<Code>(host->raw_code(kAcquireLoad));
    if (code->IsWeakObject(object)) {
      local_weak_objects_->weak_objects_in_code_local.Push(
          HeapObjectAndCode{object, code});
      concrete_visitor()->AddWeakReferenceForReferenceSummarizer(host, object);
    } else {
      MarkObject(host, object, target_worklist.value());
    }
  }
  concrete_visitor()->RecordRelocSlot(host, rinfo, object);
}

template <typename ConcreteVisitor>
void MarkingVisitorBase<ConcreteVisitor>::VisitCodeTarget(
    Tagged<InstructionStream> host, RelocInfo* rinfo) {
  DCHECK(RelocInfo::IsCodeTargetMode(rinfo->rmode()));
  Tagged<InstructionStream> target =
      InstructionStream::FromTargetAddress(rinfo->target_address());

  const auto target_worklist = MarkingHelper::ShouldMarkObject(heap_, target);
  if (!target_worklist) {
    return;
  }
  MarkObject(host, target, target_worklist.value());
  concrete_visitor()->RecordRelocSlot(host, rinfo, target);
}

template <typename ConcreteVisitor>
void MarkingVisitorBase<ConcreteVisitor>::VisitExternalPointer(
    Tagged<HeapObject> host, ExternalPointerSlot slot) {
#ifdef V8_COMPRESS_POINTERS
  DCHECK(!slot.tag_range().IsEmpty());
  const ExternalPointerHandle handle = slot.Relaxed_LoadHandle();
  ExternalPointerTable* table;
  ExternalPointerTable::Space* space;
  if (IsSharedExternalPointerType(slot.tag_range())) {
    // Client isolates do not sweep `shared_external_pointer_space()`. Live
    // client `ExternalString` entries are marked during the shared GC atomic
    // pause via `external_string_table_` while client heaps are stopped.
    if (!heap_->isolate()->owns_shareable_data()) {
      DCHECK(!HeapLayout::InWritableSharedSpace(host));
      return;
    }
    table = shared_external_pointer_table_;
    space = shared_external_pointer_space_;
  } else {
    table = external_pointer_table_;
    space = HeapLayout::InYoungGeneration(host)
                ? heap_->young_external_pointer_space()
                : heap_->old_external_pointer_space();
  }
  table->Mark(space, handle, slot.address(), slot.tag_range());
  if (slot.tag_range() != kArrayBufferExtensionTag) {
    return;
  }
  Address maybe_extension = table->Get(handle, slot.tag_range());
#else   // !V8_COMPRESS_POINTERS
  if (slot.tag_range() != kArrayBufferExtensionTag) {
    return;
  }
  Address maybe_extension = slot.load(heap_->isolate());
#endif  // !V8_COMPRESS_POINTERS
  if (maybe_extension) {
    ArrayBufferExtension* extension =
        reinterpret_cast<ArrayBufferExtension*>(maybe_extension);
#ifdef V8_COMPRESS_POINTERS
    SBXCHECK_EQ(space == heap_->young_external_pointer_space()
                    ? ArrayBufferExtension::Age::kYoung
                    : ArrayBufferExtension::Age::kOld,
                extension->age());
#endif  // V8_COMPRESS_POINTERS
    extension->Mark();
  }
}

template <typename ConcreteVisitor>
void MarkingVisitorBase<ConcreteVisitor>::VisitCppHeapPointer(
    Tagged<HeapObject> host, CppHeapPointerSlot slot) {
#ifdef V8_COMPRESS_POINTERS
  // It's crucial to only load the handle here once and avoid a double-fetch to
  // make sure that a handle (slot) has its corresponding object marked as well.
  const ExternalPointerHandle handle = slot.Relaxed_LoadHandle();
  if (handle == kNullExternalPointerHandle) {
    return;
  }
  CppHeapPointerTable* table = cpp_heap_pointer_table_;
  CppHeapPointerTable::Space* space = heap_->cpp_heap_pointer_space();
  table->Mark(space, handle, slot.address());
  Address cpp_heap_pointer = table->Get(handle, kAnyCppHeapPointer);
#else   // !V8_COMPRESS_POINTERS
  Address cpp_heap_pointer = slot.load();
#endif  // !V8_COMPRESS_POINTERS
  if (cpp_heap_pointer) {
    if (local_marking_worklists_->cpp_marking_state()) {
      local_marking_worklists_->cpp_marking_state()->MarkAndPush(
          reinterpret_cast<void*>(cpp_heap_pointer));
    } else {
      // CppHeap is not participating in this major GC (JS-only major GC with
      // stack when conservative stack scanning is unsupported). The CHPT entry
      // was still marked above.
      DCHECK(!heap_->CanCollectCppHeapWithStack());
    }
  }
}

template <typename ConcreteVisitor>
void MarkingVisitorBase<ConcreteVisitor>::VisitTrustedPointer(
    Tagged<HeapObject> host, TrustedPointerSlot slot, TrustedPointerMode mode) {
#ifdef V8_ENABLE_SANDBOX
  if (mode == TrustedPointerMode::kStrong) {
    // Load the referenced object (if the slot is initialized) and mark it as
    // alive if necessary. Indirect pointers never have to be added to a
    // remembered set because the referenced object will update the pointer
    // table entry when it is relocated.
    // The marker might visit objects whose trusted pointers to each other
    // are not yet or no longer accessible, so we must handle those here.
    Tagged<Object> value = slot.Relaxed_Load_AllowUnpublished(heap_->isolate());
    if (IsHeapObject(value)) {
      Tagged<HeapObject> obj = Cast<HeapObject>(value);
      SynchronizePageAccess(obj);
      const auto target_worklist = MarkingHelper::ShouldMarkObject(heap_, obj);
      if (!target_worklist) {
        return;
      }
      MarkObject(host, obj, target_worklist.value());
    }
  }
#else
  UNREACHABLE();
#endif
}

template <typename ConcreteVisitor>
void MarkingVisitorBase<ConcreteVisitor>::VisitTrustedPointerTableEntry(
    Tagged<HeapObject> host, TrustedPointerSlot slot) {
  concrete_visitor()->MarkPointerTableEntry(host, slot);
}

template <typename ConcreteVisitor>
void MarkingVisitorBase<ConcreteVisitor>::VisitJSDispatchTableEntry(
    Tagged<HeapObject> host, JSDispatchHandle handle) {
  DCHECK(!Is<InstructionStream>(host));
  JSDispatchTable& jdt = heap_->isolate()->js_dispatch_table();
#ifdef DEBUG
  JSDispatchTable::Space* space = heap_->js_dispatch_table_space();
  JSDispatchTable::Space* ro_space = heap_->read_only_js_dispatch_table_space();
  jdt.VerifyEntry(handle, space, ro_space);
#endif  // DEBUG

  if (jdt.IsMarked(handle)) {
    return;
  }

  jdt.Mark(handle);

  // The code objects referenced from a dispatch table entry are treated as weak
  // references for the purpose of bytecode/baseline flushing, so they are not
  // marked here. See also VisitJSFunction below.
}

template <typename ConcreteVisitor>
void MarkingVisitorBase<ConcreteVisitor>::VisitJSDispatchTableEntry(
    Tagged<InstructionStream> host, JSDispatchHandle handle) {
  JSDispatchTable& jdt = heap_->isolate()->js_dispatch_table();
#ifdef DEBUG
  JSDispatchTable::Space* space = heap_->js_dispatch_table_space();
  JSDispatchTable::Space* ro_space = heap_->read_only_js_dispatch_table_space();
  jdt.VerifyEntry(handle, space, ro_space);
#endif  // DEBUG

  if (jdt.IsMarked(handle)) {
    return;
  }

  Tagged<Code> code = UncheckedCast<Code>(host->raw_code(kAcquireLoad));
  if (code->IsWeakObject(handle)) {
    local_weak_objects_->weak_dispatch_handles_in_code_local.Push(
        DispatchHandleAndCode{handle, code});
    return;
  }

  jdt.Mark(handle);
}

// ===========================================================================
// Object participating in bytecode flushing =================================
// ===========================================================================

template <typename ConcreteVisitor>
size_t MarkingVisitorBase<ConcreteVisitor>::VisitJSFunction(
    Tagged<Map> map, Tagged<JSFunction> js_function,
    MaybeObjectSize maybe_object_size) {
  if (ShouldFlushBaselineCode(js_function)) {
    DCHECK(IsBaselineCodeFlushingEnabled(code_flush_mode_));
    return Base::VisitJSFunction(map, js_function, maybe_object_size);
  }

  // We're not flushing the Code, so mark it as alive.
  // Here we can see JSFunctions that aren't fully initialized (e.g. during
  // deserialization) so we need to check for the null handle.
  JSDispatchHandle handle(js_function->dispatch_handle());
  if (handle != kNullJSDispatchHandle) {
    // See `ProcessStrongHeapObject()` for synchronization details.
    Tagged<Code> code = heap_->isolate()->js_dispatch_table().GetCode(handle);
    // Dispatch table operations on code are synchronizing, so there's no need
    // to synchronize the page.
    const auto target_worklist = MarkingHelper::ShouldMarkObject(heap_, code);
    if (target_worklist) {
      DCHECK(IsCode(code));
      MarkObject(js_function, code, target_worklist.value());
    }
  }

  // TODO(mythria): Consider updating the check for ShouldFlushBaselineCode to
  // also include cases where there is old bytecode even when there is no
  // baseline code and remove this check here.
  if (IsByteCodeFlushingEnabled(code_flush_mode_)) {
    // At this point the JSFunction is fully initialized which is guaranteed by
    // the marking protocol. However, due to deserialization we may observe
    // fields still as `Smi::uninitialized_deserialization_value()` which is not
    // a valid bailout condition for the `TrustedCast()`.

    // The SFI itself is synchronized via acq/rel pair here.
    Tagged<Object> maybe_sfi =
        js_function->shared_function_info_.Acquire_Load();
    Tagged<SharedFunctionInfo> sfi;
    if (!TryCast(maybe_sfi, &sfi)) {
      DCHECK_EQ(maybe_sfi,
                Tagged<Smi>(Smi::uninitialized_deserialization_value()));
    }
    // Code is synchronized via acq/release pair here and in the dispatch table
    // if enabled.
    Tagged<Union<Smi, Code>> maybe_code =
        js_function->raw_code(heap_->isolate(), kAcquireLoad);
    Tagged<Code> code;
    if (!TryCast(maybe_code, &code)) {
      DCHECK_EQ(maybe_code,
                Tagged<Smi>(Smi::uninitialized_deserialization_value()));
    }
    if (!sfi.is_null() && !code.is_null() &&
        js_function->NeedsResetDueToFlushedBytecode(heap_->isolate(), sfi,
                                                    code)) {
      local_weak_objects_->flushed_js_functions_local.Push(js_function);
    }
  }

  return Base::VisitJSFunction(map, js_function, maybe_object_size);
}

template <typename ConcreteVisitor>
size_t MarkingVisitorBase<ConcreteVisitor>::VisitJSGlobalProxy(
    Tagged<Map> map, Tagged<JSGlobalProxy> object,
    MaybeObjectSize maybe_object_size) {
  this->heap_->tracer()->IncrementJSGlobalProxyCount();
  return Base::VisitJSGlobalProxy(map, object, maybe_object_size);
}

template <typename ConcreteVisitor>
size_t MarkingVisitorBase<ConcreteVisitor>::VisitSharedFunctionInfo(
    Tagged<Map> map, Tagged<SharedFunctionInfo> shared_info,
    MaybeObjectSize maybe_object_size) {
  Tagged<UnionOf<BytecodeArray, Code>> flushable_data =
      GetDataForFlushing(shared_info);

  // We found a BytecodeArray that can be flushed. Increment the age of the SFI.
  if (!flushable_data.is_null() && !should_keep_ages_unchanged_) {
    MakeOlder(shared_info);
  }

  if (flushable_data.is_null() || !ShouldFlushCode(shared_info)) {
    // If the SharedFunctionInfo doesn't have old bytecode visit the function
    // data strongly.
#ifdef V8_ENABLE_SANDBOX
    VisitTrustedPointer(
        shared_info,
        shared_info->RawTrustedPointerField(
            offsetof(SharedFunctionInfo, trusted_function_data_),
            SharedFunctionInfo::kTrustedDataTrustedPointerRange),
        TrustedPointerMode::kStrong);
#else
    VisitPointer(shared_info, shared_info->RawField(offsetof(
                                  SharedFunctionInfo, trusted_function_data_)));
#endif
    VisitPointer(shared_info,
                 shared_info->RawField(
                     offsetof(SharedFunctionInfo, untrusted_function_data_)));
  } else if (!IsByteCodeFlushingEnabled(code_flush_mode_)) {
    // If bytecode flushing is disabled but baseline code flushing is enabled
    // then we have to visit the bytecode but not the baseline code.
    DCHECK(IsBaselineCodeFlushingEnabled(code_flush_mode_));
    Tagged<Code> baseline_code = TrustedCast<Code>(flushable_data);
    // Visit the bytecode hanging off baseline code.
    VisitProtectedPointer(
        baseline_code, baseline_code->RawProtectedPointerField(
                           Code::kDeoptimizationDataOrInterpreterDataOffset));
    local_weak_objects_->code_flushing_candidates_local.Push(shared_info);
  } else {
    // In other cases, record as a flushing candidate since we have old
    // bytecode.
    local_weak_objects_->code_flushing_candidates_local.Push(shared_info);
  }
  return Base::VisitSharedFunctionInfo(map, shared_info, maybe_object_size);
}

template <typename ConcreteVisitor>
Tagged<UnionOf<BytecodeArray, Code>>
MarkingVisitorBase<ConcreteVisitor>::GetDataForFlushing(
    Tagged<SharedFunctionInfo> sfi) const {
  if (HeapLayout::InReadOnlySpace(sfi)) return {};
  if (IsFlushingDisabled(code_flush_mode_)) return {};

  // TODO(rmcilroy): Enable bytecode flushing for resumable functions.
  if (IsResumableFunction(sfi->kind()) || !sfi->allows_lazy_compilation()) {
    return {};
  }

  // Get a snapshot of the function data field if it is discardable. Note, this
  // is done this way since this function can be called by the concurrent
  // marker.
  Tagged<SharedFunctionInfo::DiscardableData> data;
  if (!sfi->CanDiscardCompiled(&data)) return {};

  if (Tagged<Code> baseline_code; TryCast<Code>(data, &baseline_code)) {
    DCHECK_EQ(baseline_code->kind(), CodeKind::BASELINE);
    // If baseline code flushing isn't enabled and we have baseline data on SFI
    // we cannot flush baseline / bytecode.
    if (!IsBaselineCodeFlushingEnabled(code_flush_mode_)) return {};
    // TODO(leszeks): Support flushing of InterpreterData.
    if (!IsBytecodeArray(baseline_code->bytecode_or_interpreter_data())) {
      return {};
    }
    return baseline_code;
  }

  if (!IsByteCodeFlushingEnabled(code_flush_mode_)) {
    // If bytecode flushing isn't enabled and there is no baseline code there is
    // nothing to flush.
    return {};
  }

  // TODO(leszeks): Support flushing of InterpreterData.
  if (Tagged<BytecodeArray> bytecode; TryCast<BytecodeArray>(data, &bytecode)) {
    return bytecode;
  }
  return {};
}

template <typename ConcreteVisitor>
bool MarkingVisitorBase<ConcreteVisitor>::ShouldFlushCode(
    Tagged<SharedFunctionInfo> sfi) const {
  // This method is used both for flushing bytecode and baseline code.
  // During last resort GCs and stress testing we consider all code old.
  return IsOld(sfi) || V8_UNLIKELY(IsForceFlushingEnabled(code_flush_mode_));
}

template <typename ConcreteVisitor>
bool MarkingVisitorBase<ConcreteVisitor>::IsOld(
    Tagged<SharedFunctionInfo> sfi) const {
  return sfi->age() >= v8_flags.bytecode_old_time;
}

template <typename ConcreteVisitor>
void MarkingVisitorBase<ConcreteVisitor>::MakeOlder(
    Tagged<SharedFunctionInfo> sfi) const {
  if (code_flushing_increase_ == 0) {
    return;
  }

  uint16_t current_age;
  uint16_t updated_age;
  do {
    current_age = sfi->age();
    // When the age is 0, it was reset by the function prologue in
    // Ignition/Sparkplug. But that might have been some time after the last
    // full GC. So in this case we don't increment the value like we normally
    // would but just set the age to 1. All non-0 values can be incremented as
    // expected (we add the number of seconds since the last GC) as they were
    // definitely last executed before the last full GC.
    updated_age = current_age == 0
                      ? 1
                      : SaturateAdd(current_age, code_flushing_increase_);
  } while (sfi->CompareExchangeAge(current_age, updated_age) != current_age);
}

template <typename ConcreteVisitor>
bool MarkingVisitorBase<ConcreteVisitor>::ShouldFlushBaselineCode(
    Tagged<JSFunction> js_function) const {
  if (!IsBaselineCodeFlushingEnabled(code_flush_mode_)) return false;
  // Do a raw read for shared and code fields here since this function may be
  // called on a concurrent thread. JSFunction itself should be fully
  // initialized here but the SharedFunctionInfo, InstructionStream objects may
  // not be initialized. We read using acquire loads to defend against that.
  Tagged<Object> maybe_shared = ACQUIRE_READ_FIELD(
      js_function, offsetof(JSFunction, shared_function_info_));
  if (!IsSharedFunctionInfo(maybe_shared)) return false;

  // See crbug.com/v8/11972 for more details on acquire / release semantics for
  // code field. We don't use release stores when copying code pointers from
  // SFI / FV to JSFunction but it is safe in practice.
  Tagged<Object> maybe_code =
      js_function->raw_code(heap_->isolate(), kAcquireLoad);

#ifdef THREAD_SANITIZER
  // This is needed because TSAN does not process the memory fence
  // emitted after page initialization.
  if (IsHeapObject(maybe_code)) {
    MemoryChunk::FromAddress(maybe_code.ptr())->SynchronizedLoad();
  }
#endif
  if (!IsCode(maybe_code)) return false;
  Tagged<Code> code = TrustedCast<Code>(maybe_code);
  if (code->kind() != CodeKind::BASELINE) return false;

  Tagged<SharedFunctionInfo> shared = Cast<SharedFunctionInfo>(maybe_shared);
  return !GetDataForFlushing(shared).is_null() && ShouldFlushCode(shared);
}

// ===========================================================================
// Fixed arrays that need incremental processing =============================
// ===========================================================================

template <typename ConcreteVisitor>
size_t MarkingVisitorBase<ConcreteVisitor>::VisitFixedArrayWithProgressTracker(
    Tagged<Map> map, Tagged<FixedArray> object,
    MarkingProgressTracker& progress_tracker) {
  static_assert(kMaxRegularHeapObjectSize % kTaggedSize == 0);
  static constexpr size_t kMaxQueuedWorklistItems = 8u;
  DCHECK(concrete_visitor()->marking_state()->IsMarked(object));

  const size_t size = FixedArray::BodyDescriptor::SizeOf(map, object);
  const size_t chunk = progress_tracker.GetNextChunkToMark();
  const size_t total_chunks = progress_tracker.TotalNumberOfChunks();
  size_t start = 0;
  size_t end = 0;
  if (chunk == 0) {
    // We just started marking the fixed array. Push the total number of chunks
    // to the marking worklist and publish it so that other markers can
    // participate.
    if (const auto target_worklist =
            MarkingHelper::ShouldMarkObject(heap_, object)) {
      DCHECK_EQ(target_worklist.value(),
                MarkingHelper::WorklistTarget::kRegular);
      const size_t scheduled_chunks =
          std::min(total_chunks, kMaxQueuedWorklistItems);
      DCHECK_GT(scheduled_chunks, 0);
      for (size_t i = 1; i < scheduled_chunks; ++i) {
        local_marking_worklists_->Push(object);
        // Publish each chunk into a new segment so that other markers would be
        // able to steal work. This is probabilistic (a single marker can be
        // fast and steal multiple segments), but it works well in practice.
        local_marking_worklists_->ShareWork();
      }
    }
    concrete_visitor()
        ->template VisitMapPointerIfNeeded<VisitorId::kVisitFixedArray>(object,
                                                                        map);
    start = FixedArray::BodyDescriptor::kStartOffset;
    end = std::min(size, MarkingProgressTracker::kChunkSize);
  } else {
    start = chunk * MarkingProgressTracker::kChunkSize;
    end = std::min(size, start + MarkingProgressTracker::kChunkSize);
  }

  // Repost the task if needed.
  if (chunk + kMaxQueuedWorklistItems < total_chunks) {
    if (const auto target_worklist =
            MarkingHelper::ShouldMarkObject(heap_, object)) {
      local_marking_worklists_->Push(object);
      local_marking_worklists_->ShareWork();
    }
  }

  if (start < end) {
    VisitPointers(object,
                  Cast<HeapObject>(object)->RawField(static_cast<int>(start)),
                  Cast<HeapObject>(object)->RawField(static_cast<int>(end)));
    return end - start;
  }

  return 0;
}

template <typename ConcreteVisitor>
size_t MarkingVisitorBase<ConcreteVisitor>::VisitFixedArray(
    Tagged<Map> map, Tagged<FixedArray> object,
    MaybeObjectSize maybe_object_size) {
  if constexpr (ConcreteVisitor::CanUpdateValuesInHeap()) {
    const bool maybe_large_object =
        MemoryChunkLayout::MaybeIsLargeDataObject(object);
    DCHECK_IMPLIES(!maybe_large_object,
                   !MutablePage::FromHeapObject(heap_->isolate(), object)
                        ->marking_progress_tracker()
                        .IsEnabled());
    if (maybe_large_object) [[unlikely]] {
      MarkingProgressTracker& progress_tracker =
          MutablePage::FromHeapObject(heap_->isolate(), object)
              ->marking_progress_tracker();
      if (progress_tracker.IsEnabled()) {
        return VisitFixedArrayWithProgressTracker(map, object,
                                                  progress_tracker);
      }
    }
  }
  return Base::VisitFixedArray(map, object, maybe_object_size);
}

// ===========================================================================
// Weak JavaScript objects ===================================================
// ===========================================================================

template <typename ConcreteVisitor>
size_t MarkingVisitorBase<ConcreteVisitor>::VisitEphemeronHashTable(
    Tagged<Map> map, Tagged<EphemeronHashTable> table, MaybeObjectSize) {
  local_weak_objects_->ephemeron_hash_tables_local.Push(table);
  const bool use_key_to_values = key_to_values_ != nullptr;

  for (InternalIndex i : table->IterateEntries()) {
    ObjectSlot key_slot =
        table->RawFieldOfElementAt(EphemeronHashTable::EntryToIndex(i));
    Tagged<HeapObject> key = Cast<HeapObject>(table->KeyAt(i, kRelaxedLoad));

    SynchronizePageAccess(key);
    concrete_visitor()->template RecordSlot<ObjectSlot, RecordYoungSlot::kYes>(
        table, key_slot, key);
    concrete_visitor()->AddWeakReferenceForReferenceSummarizer(table, key);

    ObjectSlot value_slot =
        table->RawFieldOfElementAt(EphemeronHashTable::EntryToValueIndex(i));

    // Objects in the shared heap are prohibited from being used as keys in
    // WeakMaps and WeakSets and therefore cannot be ephemeron keys. See also
    // MarkCompactCollector::ProcessEphemeron.
    DCHECK(!HeapLayout::InWritableSharedSpace(key));
    if (MarkingHelper::IsMarkedOrAlwaysLive(
            heap_, concrete_visitor()->marking_state(), key)) {
      VisitPointer(table, value_slot);
    } else {
      Tagged<Object> value_obj = table->ValueAt(i);

      if (IsHeapObject(value_obj)) {
        Tagged<HeapObject> value = Cast<HeapObject>(value_obj);
        SynchronizePageAccess(value);
        concrete_visitor()->RecordSlot(table, value_slot, value);
        concrete_visitor()->AddWeakReferenceForReferenceSummarizer(table,
                                                                   value);

        const auto target_worklist =
            MarkingHelper::ShouldMarkObject(heap_, value);
        if (!target_worklist) {
          continue;
        }

        // Revisit ephemerons with both key and value unreachable at end
        // of concurrent marking cycle.
        if (concrete_visitor()->marking_state()->IsUnmarked(value)) {
          if (V8_LIKELY(!use_key_to_values)) {
            local_weak_objects_->next_ephemerons_local.Push(
                Ephemeron{key, value});
          } else {
            auto it = key_to_values_->try_emplace(key).first;
            it->second.push_back(value);
          }
        }
      }
    }
  }
  return table->SafeSizeFromMap(map).value();
}

template <typename ConcreteVisitor>
size_t MarkingVisitorBase<ConcreteVisitor>::VisitJSWeakRef(
    Tagged<Map> map, Tagged<JSWeakRef> weak_ref,
    MaybeObjectSize maybe_object_size) {
  if (IsHeapObject(weak_ref->target())) {
    Tagged<HeapObject> target = Cast<HeapObject>(weak_ref->target());
    SynchronizePageAccess(target);
    concrete_visitor()->AddWeakReferenceForReferenceSummarizer(weak_ref,
                                                               target);
    if (MarkingHelper::IsMarkedOrAlwaysLive(
            heap_, concrete_visitor()->marking_state(), target)) {
      // Record the slot inside the JSWeakRef, since the VisitJSWeakRef above
      // didn't visit it.
      ObjectSlot slot(&weak_ref->target_);
      concrete_visitor()->RecordSlot(weak_ref, slot, target);
    } else {
      // JSWeakRef points to a potentially dead object. We have to process them
      // when we know the liveness of the whole transitive closure.
      local_weak_objects_->js_weak_refs_local.Push(weak_ref);
    }
  }
  return Base::VisitJSWeakRef(map, weak_ref, maybe_object_size);
}

template <typename ConcreteVisitor>
size_t MarkingVisitorBase<ConcreteVisitor>::VisitWeakCell(
    Tagged<Map> map, Tagged<WeakCell> weak_cell,
    MaybeObjectSize maybe_object_size) {
  Tagged<HeapObject> target = weak_cell->relaxed_target();
  Tagged<HeapObject> unregister_token = weak_cell->relaxed_unregister_token();
  SynchronizePageAccess(target);
  SynchronizePageAccess(unregister_token);
  if (MarkingHelper::IsMarkedOrAlwaysLive(
          heap_, concrete_visitor()->marking_state(), target) &&
      MarkingHelper::IsMarkedOrAlwaysLive(
          heap_, concrete_visitor()->marking_state(), unregister_token)) {
    // Record the slots inside the WeakCell, since its IterateBody doesn't visit
    // it.
    ObjectSlot slot(&weak_cell->target_);
    concrete_visitor()->RecordSlot(weak_cell, slot, target);
    slot = ObjectSlot(&weak_cell->unregister_token_);
    concrete_visitor()->RecordSlot(weak_cell, slot, unregister_token);
  } else {
    // WeakCell points to a potentially dead object or a dead unregister
    // token. We have to process them when we know the liveness of the whole
    // transitive closure.
    local_weak_objects_->weak_cells_local.Push(weak_cell);
    concrete_visitor()->AddWeakReferenceForReferenceSummarizer(weak_cell,
                                                               target);
    concrete_visitor()->AddWeakReferenceForReferenceSummarizer(
        weak_cell, unregister_token);
  }
  return Base::VisitWeakCell(map, weak_cell, maybe_object_size);
}

// ===========================================================================
// Custom weakness in descriptor arrays and transition arrays ================
// ===========================================================================

template <typename ConcreteVisitor>
size_t MarkingVisitorBase<ConcreteVisitor>::VisitDescriptorArray(
    Tagged<Map> map, Tagged<DescriptorArray> array, MaybeObjectSize) {
  this->template VisitMapPointerIfNeeded<VisitorId::kVisitDescriptorArray>(
      array, map);
  const int size = DescriptorArray::BodyDescriptor::SizeOf(map, array);
  VisitPointers(array, array->GetFirstPointerSlot(),
                array->GetDescriptorSlot(0));
  VisitPointers(array, MaybeObjectSlot(array->GetDescriptorSlot(0)),
                MaybeObjectSlot(array->GetDescriptorSlot(
                    array->number_of_all_descriptors())));
  return size;
}

template <typename ConcreteVisitor>
size_t MarkingVisitorBase<ConcreteVisitor>::VisitTransitionArray(
    Tagged<Map> map, Tagged<TransitionArray> array,
    MaybeObjectSize maybe_object_size) {
  local_weak_objects_->transition_arrays_local.Push(array);
  return Base::VisitTransitionArray(map, array, maybe_object_size);
}

template <typename ConcreteVisitor>
void FullMarkingVisitorBase<ConcreteVisitor>::MarkPointerTableEntry(
    Tagged<HeapObject> host, TrustedPointerSlot slot) {
#ifdef V8_ENABLE_SANDBOX
  TrustedPointerTagRange tag_range = slot.tag_range();

  TrustedPointerHandle handle = slot.Relaxed_LoadHandle();

  // We must not see an uninitialized 'self' indirect pointer as we might
  // otherwise fail to mark the table entry as alive.
  DCHECK_NE(handle, kNullTrustedPointerHandle);

  const bool use_shared_table = IsSharedTrustedPointerType(tag_range);
  DCHECK_EQ(use_shared_table, HeapLayout::InWritableSharedSpace(host));
  TrustedPointerTable* table = use_shared_table
                                   ? this->shared_trusted_pointer_table_
                                   : this->trusted_pointer_table_;
  TrustedPointerTable::Space* space =
      use_shared_table ? this->heap_->isolate()->shared_trusted_pointer_space()
                       : this->heap_->trusted_pointer_space();
  table->Mark(space, handle);
#else
  UNREACHABLE();
#endif
}

}  // namespace internal
}  // namespace v8

#include "src/objects/object-macros-undef.h"

#endif  // V8_HEAP_MARKING_VISITOR_INL_H_

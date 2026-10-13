// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_SANDBOX_JS_DISPATCH_TABLE_INL_H_
#define V8_SANDBOX_JS_DISPATCH_TABLE_INL_H_

#include "src/sandbox/js-dispatch-table.h"
// Include the non-inl header before the rest of the headers.

#include <atomic>

#include "src/base/synchronization-point-support.h"
#include "src/builtins/builtins-inl.h"
#include "src/common/code-memory-access-inl.h"
#include "src/execution/isolate.h"
#include "src/objects/objects-inl.h"
#include "src/sandbox/external-entity-table-inl.h"
#include "src/snapshot/embedded/embedded-data.h"

#ifdef V8_ENABLE_GENERATED_CODE_VALIDATOR
#include "src/sandbox/generated-code-validator.h"
#endif

namespace v8 {
namespace internal {

void JSDispatchEntry::MakeJSDispatchEntry(Address object, Address entrypoint,
                                          uint16_t parameter_count,
                                          bool mark_as_alive) {
  DCHECK(IsFreelistEntry());
  DCHECK_NE(entrypoint, kNullAddress);
  DCHECK_EQ(object & kHeapObjectTag, 0);
#if V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57
  DCHECK_EQ(parameter_count & ~kParameterCountMask, 0);
  Address payload = parameter_count;
#else   // !(V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57)
#if !defined(__illumos__) || !defined(V8_TARGET_ARCH_64_BIT)
  DCHECK_EQ((((object - kObjectPointerOffset) << kObjectPointerShift) >>
             kObjectPointerShift) +
                kObjectPointerOffset,
            object);
  DCHECK_EQ((object - kObjectPointerOffset) + kObjectPointerOffset, object);
  DCHECK_LT((object - kObjectPointerOffset),
            1ULL << ((sizeof(encoded_word_) * 8) - kObjectPointerShift));
#endif /* __illumos__ & 64-bit */

  Address payload = ((object - kObjectPointerOffset) << kObjectPointerShift) |
                    (parameter_count & kParameterCountMask);
#endif  // !(V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57)
  DCHECK(!(payload & kMarkingBit));
  if (mark_as_alive) payload |= kMarkingBit;
  // Updates to code_object_/encoded_word_ must use release stores (paired with
  // acquire loads in GetCodePointer()) so that background threads (such as
  // concurrent marking) that read the Code pointer do not observe an
  // uninitialized Code object on the heap.
  //
  // In addition, the parameter count (in encoded_word_ on 64-bit, or
  // parameter_count_ on 32-bit) must be written before the release store to
  // entrypoint_ (on 64-bit) / next_free_entry_ (on 32-bit) transitions the
  // entry out of the freelist state. Because that final store uses release
  // ordering (paired with the acquire load in
  // IsFreelistOrUninitializedEntry()), preceding stores to the parameter count
  // (even when relaxed) cannot be reordered past it, preventing concurrent
  // readers in GetParameterCount() from observing a non-free entry with a stale
  // parameter count.
#if V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57
  encoded_word_.store(payload, std::memory_order_relaxed);
  code_object_.store(object | kHeapObjectTag, std::memory_order_release);
#else
  encoded_word_.store(payload, std::memory_order_release);
#endif  // V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57
#ifdef V8_TARGET_ARCH_32_BIT
  parameter_count_.store(parameter_count, std::memory_order_relaxed);
#endif  // V8_TARGET_ARCH_32_BIT
  SYNCHRONIZATION_POINT_TEST_ONLY("JSDispatchEntryMake");
#ifdef V8_TARGET_ARCH_32_BIT
  entrypoint_.store(entrypoint, std::memory_order_relaxed);
  next_free_entry_.store(0, std::memory_order_release);
#else
  entrypoint_.store(entrypoint, std::memory_order_release);
#endif  // V8_TARGET_ARCH_32_BIT
  DCHECK(!IsFreelistOrUninitializedEntry());
}

Address JSDispatchEntry::GetEntrypoint() const {
  DCHECK(!IsFreelistOrUninitializedEntry());
  return entrypoint_.load(std::memory_order_relaxed);
}

Address JSDispatchEntry::GetCodePointer() const {
  DCHECK(!IsFreelistOrUninitializedEntry());
  // Use acquire loads (paired with release stores in MakeJSDispatchEntry() and
  // SetCodeAndEntrypointPointer()) to ensure the target Code object's fields on
  // the heap are visible before dereferencing the returned pointer.
#if V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57
  return code_object_.load(std::memory_order_acquire);
#else
  // The pointer tag bit (LSB) of the object pointer is used as marking bit,
  // and so may be 0 or 1 here. As the return value is a tagged pointer, the
  // bit must be 1 when returned, so we need to set it here.
  Address payload = encoded_word_.load(std::memory_order_acquire);
#if defined(__illumos__) && defined(V8_TARGET_ARCH_64_BIT)
  // Unsigned types won't sign-extend on shift-right, but we need to do
  // this with illumos VA48 addressing.
  DCHECK_EQ(kObjectPointerOffset, 0);
  return (Address)(static_cast<intptr_t>(payload) >>
                   static_cast<int>(kObjectPointerShift)) |
         kHeapObjectTag;
#else
  return ((payload >> kObjectPointerShift) + kObjectPointerOffset) |
         kHeapObjectTag;
#endif  /* __illumos__ & 64-bit */
#endif  // V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57
}

Tagged<Code> JSDispatchEntry::GetCode() const {
  return TrustedCast<Code>(Tagged<Object>(GetCodePointer()));
}

uint16_t JSDispatchEntry::GetParameterCount() const {
  // Loading a pointer out of a freed or uninitialized entry will always result
  // in an invalid pointer (e.g. upper bits set or nullptr). However, here we're
  // just loading an integer (the parameter count), so we must ensure that we're
  // not getting that from a freed or uninitialized (zero-filled) entry.
  CHECK(!IsFreelistOrUninitializedEntry());
#ifdef V8_TARGET_ARCH_32_BIT
  return parameter_count_.load(std::memory_order_relaxed);
#else
  static_assert(kParameterCountMask != 0);
  Address payload = encoded_word_.load(std::memory_order_relaxed);
  return payload & kParameterCountMask;
#endif
}

Tagged<Code> JSDispatchTable::GetCode(JSDispatchHandle handle) {
  const uint32_t index = HandleToIndex(handle);
  return at(index).GetCode();
}

void JSDispatchTable::SetCodeNoWriteBarrier(JSDispatchHandle handle,
                                            Tagged<Code> new_code,
                                            Isolate* isolate) {
  SetCodeAndEntrypointNoWriteBarrier(handle, new_code,
                                     new_code->instruction_start(), isolate);
}

void JSDispatchTable::SetCode(JSDispatchHandle handle, Tagged<Code> new_code,
                              Tagged<HeapObject> host, Isolate* isolate,
                              WriteBarrierMode mode) {
  SetCodeNoWriteBarrier(handle, new_code, isolate);
  WriteBarrier::ForJSDispatchHandle(host, handle, mode);
}

void JSDispatchTable::SetCodeKeepTieringRequestNoWriteBarrier(
    JSDispatchHandle handle, Tagged<Code> new_code, Isolate* isolate) {
  if (IsTieringRequested(handle)) {
    SetCodeAndEntrypointNoWriteBarrier(handle, new_code, GetEntrypoint(handle),
                                       isolate);
  } else {
    SetCodeAndEntrypointNoWriteBarrier(handle, new_code,
                                       new_code->instruction_start(), isolate);
  }
}

void JSDispatchTable::SetCodeKeepTieringRequest(JSDispatchHandle handle,
                                                Tagged<Code> new_code,
                                                Tagged<HeapObject> host,
                                                Isolate* isolate,
                                                WriteBarrierMode mode) {
  SetCodeKeepTieringRequestNoWriteBarrier(handle, new_code, isolate);
  WriteBarrier::ForJSDispatchHandle(host, handle, mode);
}

void JSDispatchTable::SetCodeAndEntrypointNoWriteBarrier(
    JSDispatchHandle handle, Tagged<Code> new_code, Address new_entrypoint,
    Isolate* isolate) {
  DCHECK_NE(new_entrypoint, kNullAddress);
  SBXCHECK(IsCompatibleCode(new_code, GetParameterCount(handle)));
  SBXCHECK(!new_code->marked_for_deoptimization());

  // The object should be in old space to avoid creating old-to-new references.
  DCHECK(!HeapLayout::InYoungGeneration(new_code));

#ifdef V8_ENABLE_GENERATED_CODE_VALIDATOR
  CHECK(GeneratedCodeValidator::IsValidated(new_code));
#endif  // V8_ENABLE_GENERATED_CODE_VALIDATOR

  uint32_t index = HandleToIndex(handle);
  DCHECK_GE(index, kEndOfReadOnlyIndex);
  CFIMetadataWriteScope write_scope("JSDispatchTable update");
  at(index).SetCodeAndEntrypointPointer(new_code.ptr(), new_entrypoint,
                                        isolate);
}

void JSDispatchTable::SetTieringRequest(JSDispatchHandle handle,
                                        TieringBuiltin builtin,
                                        Isolate* isolate) {
  DCHECK(IsValidTieringBuiltin(builtin));
  uint32_t index = HandleToIndex(handle);
  DCHECK_GE(index, kEndOfReadOnlyIndex);
  CFIMetadataWriteScope write_scope("JSDispatchTable update");
  at(index).SetEntrypointPointer(
      isolate->builtin_entry_table()[static_cast<uint32_t>(builtin)]);
}

bool JSDispatchTable::IsTieringRequested(JSDispatchHandle handle) {
  uint32_t index = HandleToIndex(handle);
  DCHECK_GE(index, kEndOfReadOnlyIndex);
  Address entrypoint = at(index).GetEntrypoint();
  Address code_entrypoint = at(index).GetCode()->instruction_start();
  return code_entrypoint != entrypoint;
}

bool JSDispatchTable::IsTieringRequested(JSDispatchHandle handle,
                                         TieringBuiltin builtin,
                                         Isolate* isolate) {
  uint32_t index = HandleToIndex(handle);
  DCHECK_GE(index, kEndOfReadOnlyIndex);
  Address entrypoint = at(index).GetEntrypoint();
  Address code_entrypoint = at(index).GetCode()->instruction_start();
  if (entrypoint == code_entrypoint) return false;
  return entrypoint == EmbeddedData::FromBlob(isolate).InstructionStartOf(
                           static_cast<Builtin>(builtin));
}

void JSDispatchTable::ResetTieringRequest(JSDispatchHandle handle) {
  uint32_t index = HandleToIndex(handle);
  DCHECK_GE(index, kEndOfReadOnlyIndex);
  CFIMetadataWriteScope write_scope("JSDispatchTable update");
  at(index).SetEntrypointPointer(at(index).GetCode()->instruction_start());
}

JSDispatchHandle JSDispatchTable::AllocateAndInitializeEntry(
    Space* space, uint16_t parameter_count, Tagged<Code> new_code) {
  if (auto res =
          TryAllocateAndInitializeEntry(space, parameter_count, new_code)) {
    return *res;
  }
  V8::FatalProcessOutOfMemory(nullptr,
                              "JSDispatchTable::AllocateAndInitializeEntry");
}

std::optional<JSDispatchHandle> JSDispatchTable::TryAllocateAndInitializeEntry(
    Space* space, uint16_t parameter_count, Tagged<Code> new_code) {
  DCHECK(space->BelongsTo(this));
  // Disabled builtins should be replaced with the kIllegal by the caller.
  // This DCHECK is just for convenience, next SBXCHECK(IsCompatibleCode())
  // will catch disabled builtins anyway.
  DCHECK(!new_code->is_disabled_builtin());
  DCHECK_NE(new_code->instruction_start(), kNullAddress);
  SBXCHECK(IsCompatibleCode(new_code, parameter_count));
  SBXCHECK(!new_code->marked_for_deoptimization());

#ifdef V8_ENABLE_GENERATED_CODE_VALIDATOR
  CHECK(GeneratedCodeValidator::IsValidated(new_code));
#endif  // V8_ENABLE_GENERATED_CODE_VALIDATOR

  uint32_t index;
  if (auto maybe_index = TryAllocateEntry(space)) {
    index = *maybe_index;
  } else {
    return {};
  }
  JSDispatchEntry& entry = at(index);
  CFIMetadataWriteScope write_scope("JSDispatchTable initialize");
  entry.MakeJSDispatchEntry(new_code.address(), new_code->instruction_start(),
                            parameter_count, space->allocate_black());
  return IndexToHandle(index);
}

void JSDispatchEntry::SetCodeAndEntrypointPointer(Address new_object,
                                                  Address new_entrypoint,
                                                  Isolate* isolate) {
  DCHECK_NE(new_entrypoint, kNullAddress);
  // Updates to code_object_/encoded_word_ must use release stores (paired with
  // acquire loads in GetCodePointer()) so that background threads that read the
  // new Code pointer do not observe an uninitialized Code object on the heap.
#if V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57
  DCHECK(Internals::HasHeapObjectTag(new_object));
  entrypoint_.store(new_entrypoint, std::memory_order_relaxed);
  code_object_.store(new_object, std::memory_order_release);
#else   // !(V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57)
  Address old_payload = encoded_word_.load(std::memory_order_relaxed);
  Address marking_bit = old_payload & kMarkingBit;
  Address parameter_count = old_payload & kParameterCountMask;
  // We want to preserve the marking bit of the entry. Since that happens to
  // be the tag bit of the pointer, we need to explicitly clear it here.
  Address object =
      ((new_object - kObjectPointerOffset) << kObjectPointerShift) &
      ~kMarkingBit;
  Address new_payload = object | marking_bit | parameter_count;
  entrypoint_.store(new_entrypoint, std::memory_order_relaxed);
  if (!isolate->isolate_data()->is_marking()) {
    encoded_word_.store(new_payload, std::memory_order_release);
  } else {
    while (true) {
      if (encoded_word_.compare_exchange_weak(old_payload, new_payload,
                                              std::memory_order_release,
                                              std::memory_order_relaxed)) {
        break;
      }
      marking_bit = old_payload & kMarkingBit;
      DCHECK_EQ(parameter_count, old_payload & kParameterCountMask);
      new_payload = object | marking_bit | parameter_count;
    }
  }
#endif  // !(V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57)
  DCHECK(!IsFreelistOrUninitializedEntry());
}

void JSDispatchEntry::SetEntrypointPointer(Address new_entrypoint) {
  DCHECK_NE(new_entrypoint, kNullAddress);
  entrypoint_.store(new_entrypoint, std::memory_order_relaxed);
}

void JSDispatchEntry::MakeFreelistEntry(uint32_t next_entry_index) {
#ifdef V8_TARGET_ARCH_64_BIT
  Address payload = kFreeEntryTag | next_entry_index;
  entrypoint_.store(payload, std::memory_order_release);
#else
  // Store index + 1 such that we can use 0 for non-free entries.
  next_free_entry_.store(next_entry_index + 1, std::memory_order_release);
  entrypoint_.store(kNullAddress, std::memory_order_relaxed);
#endif
#if V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57
  code_object_.store(kNullAddress, std::memory_order_relaxed);
#endif  // V8_TARGET_ARCH_X64 && V8_SUPPORT_LA57
  // Set the parameter count to 0xffff (kMaxUInt16 / kParameterCountMask) rather
  // than 0 (kDontAdaptArgumentsSentinel) while keeping the marking bit and code
  // pointer bits zeroed. Since 0xffff exceeds Code::kMaxArguments, a freelist
  // entry never holds a valid parameter count. This prevents two issues:
  // 1. Concurrent sweeping in GetParameterCount(): if an entry is swept while a
  //    background compiler thread is between the
  //    IsFreelistOrUninitializedEntry() check and the parameter count load in
  //    GetParameterCount(), or if the relaxed store below is reordered before
  //    the entrypoint_ store on weak memory models, the reader observes 0xffff
  //    rather than 0.
  // 2. Direct parameter count loads in generated code (such as
  //    LoadParameterCountFromJSDispatchTable), which load the 16-bit parameter
  //    count directly without checking IsFreelistEntry(), will never match an
  //    expected parameter count of 0 on a freed entry.
#ifdef V8_TARGET_ARCH_32_BIT
  parameter_count_.store(kMaxUInt16, std::memory_order_relaxed);
#endif
  encoded_word_.store(kParameterCountMask, std::memory_order_relaxed);
  DCHECK(IsFreelistEntry());
}

#ifdef V8_TARGET_ARCH_64_BIT
bool JSDispatchEntry::IsFreelistEntry(Address entrypoint) const {
#ifdef __illumos__
  // See the illumos definition of kFreeEntryTag for why we have to do this.
  return (entrypoint & 0xffff000000000000ull) == kFreeEntryTag;
#else
  return (entrypoint & kFreeEntryTag) == kFreeEntryTag;
#endif /* __illumos__ */
}
#endif

bool JSDispatchEntry::IsFreelistEntry() const {
#ifdef V8_TARGET_ARCH_64_BIT
  auto entrypoint = entrypoint_.load(std::memory_order_acquire);
  return IsFreelistEntry(entrypoint);
#else
  return next_free_entry_.load(std::memory_order_acquire) != 0;
#endif
}

bool JSDispatchEntry::IsFreelistOrUninitializedEntry() const {
#ifdef V8_TARGET_ARCH_64_BIT
  auto entrypoint = entrypoint_.load(std::memory_order_acquire);
  return entrypoint == kNullAddress || IsFreelistEntry(entrypoint);
#else
  return next_free_entry_.load(std::memory_order_acquire) != 0 ||
         entrypoint_.load(std::memory_order_acquire) == kNullAddress;
#endif
}

std::optional<uint32_t> JSDispatchEntry::GetNextFreelistEntryIndex() const {
#ifdef V8_TARGET_ARCH_64_BIT
  auto entrypoint = entrypoint_.load(std::memory_order_relaxed);
  // The entry may have been concurrently claimed and overwritten by another
  // allocation, or corrupted from within the sandbox. Return nullopt so the
  // allocator's compare-exchange fails: a benign allocation race then retries,
  // while a corrupted entry that reaches a successful allocation is caught by
  // the CHECK_IMPLIES in TryAllocateEntryFromFreelist.
  if (!IsFreelistEntry(entrypoint)) return std::nullopt;
  uint32_t next_freelist_entry = static_cast<uint32_t>(entrypoint);
  DCHECK_LT(next_freelist_entry, kMaxJSDispatchEntries);
  return next_freelist_entry;
#else
  // See the comment above. A value of 0 marks a non-free entry, so the entry
  // was concurrently claimed (or corrupted) and is no longer on the freelist.
  uint32_t next_free_entry = next_free_entry_.load(std::memory_order_relaxed);
  if (next_free_entry == 0) return std::nullopt;
  return next_free_entry - 1;
#endif
}

void JSDispatchEntry::Mark() {
  encoded_word_.fetch_or(kMarkingBit, std::memory_order_relaxed);
}

void JSDispatchEntry::Unmark() {
  DCHECK(Isolate::Current()->heap()->IsInGC());
  Address value = encoded_word_.load(std::memory_order_relaxed);
  value &= ~kMarkingBit;
  encoded_word_.store(value, std::memory_order_relaxed);
}

bool JSDispatchEntry::IsMarked() const {
  Address value = encoded_word_.load(std::memory_order_relaxed);
  return value & kMarkingBit;
}

Address JSDispatchTable::GetEntrypoint(JSDispatchHandle handle) {
  uint32_t index = HandleToIndex(handle);
  return at(index).GetEntrypoint();
}

Address JSDispatchTable::GetCodeAddress(JSDispatchHandle handle) {
  uint32_t index = HandleToIndex(handle);
  Address ptr = at(index).GetCodePointer();
  DCHECK(Internals::HasHeapObjectTag(ptr));
  return ptr;
}

uint16_t JSDispatchTable::GetParameterCount(JSDispatchHandle handle) {
  uint32_t index = HandleToIndex(handle);
  return at(index).GetParameterCount();
}

void JSDispatchTable::Mark(JSDispatchHandle handle) {
  uint32_t index = HandleToIndex(handle);

  // The read-only space is immortal and cannot be written to.
  if (index < kEndOfReadOnlyIndex) return;

  CFIMetadataWriteScope write_scope("JSDispatchTable write");
  at(index).Mark();
}

bool JSDispatchTable::IsMarked(JSDispatchHandle handle) {
  const uint32_t index = HandleToIndex(handle);
  // The read-only space is immortal and always considered alive.
  if (index < kEndOfReadOnlyIndex) {
    return true;
  }
  return at(index).IsMarked();
}

#if defined(DEBUG) || defined(VERIFY_HEAP)
void JSDispatchTable::VerifyEntry(JSDispatchHandle handle, Space* space,
                                  Space* ro_space) {
  DCHECK(space->BelongsTo(this));
  DCHECK(ro_space->BelongsTo(this));
  if (handle == kNullJSDispatchHandle) {
    return;
  }
  uint32_t index = HandleToIndex(handle);
  if (ro_space->Contains(index)) {
    CHECK(at(index).IsMarked());
  } else {
    CHECK(space->Contains(index));
  }
}
#endif  // defined(DEBUG) || defined(VERIFY_HEAP)

template <typename Callback>
void JSDispatchTable::IterateActiveEntriesIn(Space* space, Callback callback) {
  IterateEntriesIn(space, [&](uint32_t index) {
    if (!at(index).IsFreelistEntry()) {
      callback(IndexToHandle(index));
    }
  });
}

template <typename Callback>
void JSDispatchTable::IterateMarkedEntriesIn(Space* space, Callback callback) {
  IterateEntriesIn(space, [&](uint32_t index) {
    if (at(index).IsMarked()) {
      callback(IndexToHandle(index));
    }
  });
}

template <typename Callback>
uint32_t JSDispatchTable::Sweep(Space* space, Counters* counters,
                                Callback callback) {
  uint32_t num_live_entries = GenericSweep(space, callback);
  counters->js_dispatch_table_entries_count()->AddSample(num_live_entries);
  return num_live_entries;
}

// LINT.IfChange(IsCompatibleCode)
// static
bool JSDispatchTable::IsCompatibleCode(Tagged<Code> code,
                                       uint16_t parameter_count) {
  if (code->entrypoint_tag() != kJSEntrypointTag) {
    // Target code doesn't use JS linkage. This cannot be valid.
    return false;
  }
  DCHECK_IMPLIES(code->is_builtin(),
                 Builtins::HasJSLinkage(code->builtin_id()));

  if (code->parameter_count() == parameter_count) {
    DCHECK_IMPLIES(code->is_builtin(),
                   parameter_count ==
                       Builtins::GetFormalParameterCount(code->builtin_id()));
    // Dispatch entry and code have the same signature. This is correct.
    return true;
  }

  // Signature mismatch. This is mostly not safe, except for certain varargs
  // builtins which are able to correctly handle such a mismatch. Examples
  // include builtins like the InterpreterEntryTrampoline or the JSToWasm
  // wrappers which determine their actual parameter count at runtime (see
  // CodeStubAssembler::EmitBuiltinProlog()), or internal builtins that end up
  // tailcalling into other code such as CompileLazy.
  //
  // Currently, we also allow this for testing code (from our test suites).
  // TODO(saelo): maybe we should also forbid this just to be sure.
  if (code->kind() == CodeKind::FOR_TESTING_JS) {
    return true;
  }
  DCHECK(code->is_builtin());
  DCHECK_EQ(code->parameter_count(), kDontAdaptArgumentsSentinel);
  return Builtins::IsJSTrampoline(code->builtin_id());
}
// LINT.ThenChange(/src/builtins/builtins-inl.h:IsCompatibleJSBuiltin)

}  // namespace internal
}  // namespace v8


#endif  // V8_SANDBOX_JS_DISPATCH_TABLE_INL_H_

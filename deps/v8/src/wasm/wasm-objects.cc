// Copyright 2015 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/wasm-objects.h"

#if V8_TARGET_OS_LINUX
#include <sys/mman.h>
#include <sys/stat.h>
// `sys/mman.h defines `MAP_TYPE`, but `MAP_TYPE` also gets defined within V8.
// Since we don't need `sys/mman.h`'s `MAP_TYPE`, we undefine it immediately
// after the `#include`.
#undef MAP_TYPE
#endif  // V8_TARGET_OS_LINUX

#include <bit>
#include <optional>

#include "src/base/iterator.h"
#include "src/base/unique-array.h"
#include "src/base/vector.h"
#include "src/builtins/builtins-inl.h"
#include "src/compiler/wasm-compiler.h"
#include "src/debug/debug.h"
#include "src/execution/futex-emulation.h"
#include "src/heap/factory-inl.h"
#include "src/logging/counters.h"
#include "src/objects/heap-object-field-inl.h"
#include "src/objects/heap-object-set-map-inl.h"
#include "src/objects/js-array-buffer-inl.h"
#include "src/objects/managed-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/oddball.h"
#include "src/objects/shared-function-info.h"
#include "src/roots/roots-inl.h"
#include "src/tracing/trace-event.h"
#include "src/utils/utils.h"
#include "src/wasm/canonical-types.h"
#include "src/wasm/code-space-access.h"
#include "src/wasm/module-compiler.h"
#include "src/wasm/module-decoder.h"
#include "src/wasm/module-instantiate.h"
#include "src/wasm/stacks.h"
#include "src/wasm/value-type.h"
#include "src/wasm/wasm-code-manager.h"
#include "src/wasm/wasm-code-pointer-table-inl.h"
#include "src/wasm/wasm-engine.h"
#include "src/wasm/wasm-export-wrapper-cache.h"
#include "src/wasm/wasm-import-wrapper-cache.h"
#include "src/wasm/wasm-limits.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-objects-inl.h"
#include "src/wasm/wasm-subtyping.h"
#include "src/wasm/wasm-value.h"

#if V8_ENABLE_DRUMBRAKE
#include "src/wasm/interpreter/wasm-interpreter-inl.h"
#include "src/wasm/interpreter/wasm-interpreter-runtime.h"
#endif  // V8_ENABLE_DRUMBRAKE

// Needs to be last so macros do not get undefined.
#include "src/objects/object-macros.h"

#define TRACE_IFT(...)              \
  do {                              \
    if (false) PrintF(__VA_ARGS__); \
  } while (false)

namespace v8 {
namespace internal {

namespace {

// Utilities for handling "uses" lists. We reserve one slot for the
// used length, then store pairs of (instance, table_index).
static constexpr int kReservedSlotOffset = 1;
void SetUsedLength(Tagged<ProtectedWeakFixedArray> uses, int length) {
  // {set} includes a DCHECK for sufficient capacity.
  uses->set(0, Smi::FromInt(length));
}
int GetUsedLength(Tagged<ProtectedWeakFixedArray> uses) {
  if (uses->length().value() == 0) return 0;
  return Cast<Smi>(uses->get(0)).value();
}
void SetEntry(Tagged<ProtectedWeakFixedArray> uses, int slot_index,
              Tagged<WasmTrustedInstanceData> user, int table_index) {
  DCHECK(slot_index & 1);
  uses->set(slot_index, MakeWeak(user));
  uses->set(slot_index + 1, Smi::FromInt(table_index));
}
// These are two separate functions because GCMole produces bogus warnings
// when we return a std::pair<A, B> and call it as `auto [a, b] = ...`.
Tagged<WasmTrustedInstanceData> GetInstance(
    Tagged<ProtectedWeakFixedArray> uses, int slot_index) {
  DCHECK(slot_index & 1);
  return TrustedCast<WasmTrustedInstanceData>(
      uses->get(slot_index).GetHeapObjectAssumeWeak());
}
int GetTableIndex(Tagged<ProtectedWeakFixedArray> uses, int slot_index) {
  DCHECK(slot_index & 1);
  return Cast<Smi>(uses->get(slot_index + 1)).value();
}
void CopyEntry(Tagged<ProtectedWeakFixedArray> dst, int dst_index,
               Tagged<ProtectedWeakFixedArray> src, int src_index) {
  DCHECK(dst_index & 1);
  DCHECK(src_index & 1);
  // There shouldn't be a reason to copy cleared entries.
  DCHECK(
      IsWasmTrustedInstanceData(src->get(src_index).GetHeapObjectAssumeWeak()));
  DCHECK(IsSmi(src->get(src_index + 1)));
  dst->set(dst_index, src->get(src_index));
  dst->set(dst_index + 1, src->get(src_index + 1));
}

// Allocates a Wasm JS wrapper object using `maybe_map` (e.g. a derived map
// when constructed via `new` in JS), or falls back to `default_constructor`'s
// initial map for internal allocations.
DirectHandle<JSObject> NewWasmJSObject(
    Isolate* isolate, MaybeDirectHandle<Map> maybe_map,
    DirectHandle<JSFunction> default_constructor,
    AllocationType allocation = AllocationType::kYoung) {
  DirectHandle<Map> map;
  if (!maybe_map.ToHandle(&map)) {
    map = direct_handle(default_constructor->initial_map(), isolate);
  }
  return isolate->factory()->NewJSObjectFromMap(map, allocation);
}

}  // namespace

// Import a few often used types from the wasm namespace.
using WasmFunction = wasm::WasmFunction;
using WasmModule = wasm::WasmModule;

// static
DirectHandle<WasmModuleObject> WasmModuleObject::New(
    Isolate* isolate, DirectHandle<Script> script,
    MaybeDirectHandle<Map> maybe_map) {
  DCHECK_EQ(script->type(), Script::Type::kWasm);
  DirectHandle<WasmModuleObject> module_object = Cast<WasmModuleObject>(
      NewWasmJSObject(isolate, maybe_map, isolate->wasm_module_constructor()));
  module_object->set_managed_native_module(
      Cast<CppGCManaged<wasm::NativeModule>>(
          script->wasm_managed_native_module()));
  module_object->set_script(*script);
  module_object->set_flags(0);
  return module_object;
}

DirectHandle<String> WasmModuleObject::ExtractUtf8StringFromModuleBytes(
    Isolate* isolate, base::Vector<const uint8_t> wire_bytes,
    wasm::WireBytesRef ref, InternalizeString internalize, SharedFlag shared) {
  base::Vector<const uint8_t> name_vec =
      wire_bytes.SubVector(ref.offset(), ref.end_offset());
  // UTF8 validation happens at decode time.
  DCHECK(unibrow::Utf8::ValidateEncoding(name_vec.begin(), name_vec.size()));
  auto* factory = isolate->factory();
  DCHECK_IMPLIES(shared, !internalize);
  return internalize
             ? factory->InternalizeUtf8String(
                   {reinterpret_cast<const char*>(name_vec.begin()),
                    name_vec.size()})
             : factory
                   ->NewStringFromUtf8(
                       name_vec, UnicodeConfig(unibrow::Utf8Variant::kLossyUtf8,
                                               SharedFlag{false}, shared))
                   .ToHandleChecked();
}

MaybeDirectHandle<String> WasmModuleObject::GetModuleNameOrNull(
    Isolate* isolate, DirectHandle<WasmModuleObject> module_object) {
  CppGCManaged<wasm::NativeModule>::Ptr native_module =
      module_object->native_module();
  const WasmModule* module = native_module->module();
  if (!module->name.is_set()) return {};
  return ExtractUtf8StringFromModuleBytes(isolate, native_module->wire_bytes(),
                                          module->name, kNoInternalize);
}

MaybeDirectHandle<String> WasmModuleObject::GetFunctionNameOrNull(
    Isolate* isolate, DirectHandle<WasmModuleObject> module_object,
    uint32_t func_index) {
  CppGCManaged<wasm::NativeModule>::Ptr native_module =
      module_object->native_module();
  const WasmModule* module = native_module->module();
  DCHECK_LT(func_index, module->functions.size());
  wasm::WireBytesRef name = module->lazily_generated_names.LookupFunctionName(
      wasm::ModuleWireBytes(native_module->wire_bytes()), func_index);
  if (!name.is_set()) return {};
  return ExtractUtf8StringFromModuleBytes(isolate, native_module->wire_bytes(),
                                          name, kNoInternalize);
}

base::Vector<const uint8_t> WasmModuleObject::GetRawFunctionName(
    int func_index) {
  if (func_index == wasm::kAnonymousFuncIndex) {
    return base::Vector<const uint8_t>({nullptr, 0});
  }
  CppGCManaged<wasm::NativeModule>::Ptr native_mod = native_module();
  const WasmModule* module = native_mod->module();
  DCHECK_GT(module->functions.size(), func_index);
  wasm::ModuleWireBytes wire_bytes(native_mod->wire_bytes());
  wasm::WireBytesRef name_ref =
      module->lazily_generated_names.LookupFunctionName(wire_bytes, func_index);
  wasm::WasmName name = wire_bytes.GetNameOrNull(name_ref);
  return base::Vector<const uint8_t>::cast(name);
}

namespace {
void UpdateDispatchTableForCapiFunction(
    Isolate* isolate, DirectHandle<WasmDispatchTable> dispatch_table,
    int start_index, int count, DirectHandle<WasmInternalFunction> internal);

void UpdateDispatchTableMultiple(Isolate* isolate,
                                 DirectHandle<WasmDispatchTable> dispatch_table,
                                 int start_index, int count,
                                 DirectHandle<WasmInternalFunction> internal) {
  int func_index = internal->function_index();
  if (func_index >= 0) {
    DirectHandle<WasmTrustedInstanceData> target_instance_data(
        internal->instance_data(), isolate);
    const wasm::WasmModule* module = target_instance_data->module();
    SBXCHECK_BOUNDS(func_index, module->functions.size());
    auto* wasm_function = module->functions.data() + func_index;
    for (int i = 0; i < count; ++i) {
      WasmTableObject::UpdateDispatchTable(isolate, dispatch_table,
                                           start_index + i, wasm_function,
                                           target_instance_data
#if V8_ENABLE_DRUMBRAKE
                                           ,
                                           func_index
#endif  // V8_ENABLE_DRUMBRAKE
      );
    }
  } else {
    DCHECK_EQ(-1, func_index);
    UpdateDispatchTableForCapiFunction(isolate, dispatch_table, start_index,
                                       count, internal);
  }
}
}  // namespace

DirectHandle<WasmTableObject> WasmTableObject::New(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
    wasm::ValueType type, wasm::CanonicalValueType canonical_type,
    uint32_t initial, bool has_maximum, uint64_t maximum,
    DirectHandle<Object> initial_value, wasm::AddressType address_type,
    DirectHandle<WasmDispatchTable>* out_dispatch_table,
    MaybeDirectHandle<Map> maybe_map) {
  CHECK(type.is_ref());

  DCHECK_LE(initial, wasm::max_table_size());
  DirectHandle<FixedArray> entries = isolate->factory()->NewFixedArray(initial);
  for (uint32_t i = 0; i < initial; ++i) {
    entries->set(i, *initial_value);
  }
  bool is_function_table = canonical_type.IsFunctionType();
  DirectHandle<WasmDispatchTable> dispatch_table =
      is_function_table
          ? isolate->factory()->NewWasmDispatchTable(initial, canonical_type)
          : isolate->factory()->empty_wasm_dispatch_table();

  if (is_function_table && initial > 0 && !IsWasmNull(*initial_value) &&
      IsWasmFuncRef(*initial_value)) {
    DirectHandle<WasmInternalFunction> internal(
        Cast<WasmFuncRef>(*initial_value)->internal(isolate), isolate);

    // The entries array was filled with *initial_value above, so this loop
    // only has to do the dispatch-table half.
    UpdateDispatchTableMultiple(isolate, dispatch_table, 0,
                                static_cast<int>(initial), internal);
  }

  DirectHandle<UnionOf<Undefined, Number, BigInt>> max =
      isolate->factory()->undefined_value();
  if (has_maximum) {
    if (address_type == wasm::AddressType::kI32) {
      DCHECK_GE(kMaxUInt32, maximum);
      max = isolate->factory()->NewNumber(maximum);
    } else {
      max = BigInt::FromUint64(isolate, maximum);
    }
  }

  DirectHandle<JSFunction> table_ctor(
      isolate->native_context()->wasm_table_constructor(), isolate);
  DirectHandle<WasmTableObject> table_obj =
      Cast<WasmTableObject>(NewWasmJSObject(isolate, maybe_map, table_ctor));
  DisallowGarbageCollection no_gc;

  if (!trusted_data.is_null()) {
    table_obj->set_trusted_data(*trusted_data);
  } else {
    table_obj->clear_trusted_data();
  }
  table_obj->set_entries(*entries);
  table_obj->set_current_length(initial);
  table_obj->set_maximum_length(*max);
  table_obj->set_raw_type(static_cast<int>(type.raw_bit_field()));
  table_obj->set_address_type(address_type);
  table_obj->set_padding_for_address_type_0(0);
  table_obj->set_padding_for_address_type_1(0);
#if TAGGED_SIZE_8_BYTES
  table_obj->set_padding_for_address_type_2(0);
#endif

  table_obj->set_trusted_dispatch_table(*dispatch_table);
  if (out_dispatch_table) *out_dispatch_table = dispatch_table;
  return table_obj;
}

int WasmTableObject::Grow(Isolate* isolate, DirectHandle<WasmTableObject> table,
                          DirectHandle<WasmDispatchTable> dispatch_table,
                          uint32_t count, DirectHandle<Object> init_value) {
  uint32_t old_size = table->current_length();
  if (count == 0) return old_size;  // Degenerate case: nothing to do.

  // Check if growing by {count} is valid.
  static_assert(wasm::kV8MaxWasmTableSize <= kMaxUInt32);
  uint64_t static_max_size = wasm::max_table_size();
  uint32_t max_size = static_cast<uint32_t>(std::min(
      static_max_size, table->maximum_length_u64().value_or(static_max_size)));
  SBXCHECK_LE(old_size, max_size);
  if (count > max_size - old_size) return -1;

  uint32_t new_size = old_size + count;
  // Even with 2x over-allocation, there should not be an integer overflow.
  static_assert(wasm::kV8MaxWasmTableSize <= kMaxInt / 2);
  DCHECK_GE(kMaxInt, new_size);
  const uint32_t old_capacity = table->entries()->length().value();
  if (new_size > old_capacity) {
    uint32_t grow = new_size - old_capacity;
    // Grow at least by the old capacity, to implement exponential growing.
    grow = std::max(grow, old_capacity);
    // Never grow larger than the max size.
    grow = std::min(grow, max_size - old_capacity);
    auto new_store = isolate->factory()->CopyFixedArrayAndGrow(
        direct_handle(table->entries(), isolate), grow);
    table->set_entries(*new_store, WriteBarrierMode::UPDATE_WRITE_BARRIER);
  }

  bool has_dispatch_table = !dispatch_table.is_identical_to(
      isolate->factory()->empty_wasm_dispatch_table());
  if (has_dispatch_table) {
    SBXCHECK_EQ(old_size, dispatch_table->length());
    dispatch_table = WasmDispatchTable::Grow(isolate, dispatch_table, new_size);
    table->set_trusted_dispatch_table(*dispatch_table);
    DCHECK_EQ(new_size, table->trusted_dispatch_table(isolate)->length());

#if V8_ENABLE_DRUMBRAKE
    if (v8_flags.wasm_jitless) {
      // SANDBOX SAFETY: `UpdateIndirectCallTable` -> `GetOrCreateInterpreter*`
      // can allocate (via `Managed::From` -> `NewForeign`) and trigger GC.
      // `ProtectedWeakFixedArray` lives in trusted space, which *is* an
      // evacuation candidate during mark-compact.
      // In default V8 builds (`v8_enable_direct_handle = false`) conservative
      // stack scanning is off and a raw `Tagged<>` on the C++ stack is not a
      // known GC root, so it would become a stale pointer to freed/moved memory
      // across the call.
      // Wrap `uses` in a `DirectHandle` so its slot is tracked through GC.
      DirectHandle<ProtectedWeakFixedArray> uses(
          dispatch_table->protected_uses(), isolate);
      int used_length = GetUsedLength(*uses);
      for (int i = kReservedSlotOffset; i < used_length; i += 2) {
        if (uses->get(i).IsCleared()) continue;
        Tagged<WasmTrustedInstanceData> instance = GetInstance(*uses, i);
        if (instance->has_interpreter_handle()) {
          int table_index = GetTableIndex(*uses, i);
          wasm::WasmInterpreterRuntime::UpdateIndirectCallTable(
              isolate, direct_handle(instance, isolate), table_index);
        }
      }
    }
#endif  // V8_ENABLE_DRUMBRAKE
  }

  // Only update the current length after all allocations of sub-objects
  // (in particular: the new dispatch table) are done, so that heap verification
  // can assert that the dispatch table's length matches the table's length.
  table->set_current_length(new_size);

  for (uint32_t entry = old_size; entry < new_size; ++entry) {
    WasmTableObject::Set(isolate, table, dispatch_table, entry, init_value);
  }
  return old_size;
}

MaybeDirectHandle<Object> WasmTableObject::JSToWasmElement(
    Isolate* isolate, DirectHandle<WasmTableObject> table,
    DirectHandle<Object> entry, const char** error_message) {
  const WasmModule* module = !table->has_trusted_data()
                                 ? nullptr
                                 : table->trusted_data(isolate)->module();
  return wasm::JSToWasmObject(isolate, module, entry, table->type(module),
                              error_message);
}

void WasmTableObject::SetFunctionTableEntry(
    Isolate* isolate, DirectHandle<WasmTableObject> table,
    DirectHandle<WasmDispatchTable> dispatch_table, int entry_index,
    DirectHandle<Object> entry) {
  if (IsWasmNull(*entry)) {
    dispatch_table->Clear(entry_index, WasmDispatchTable::kExistingEntry);
    table->entries()->set(entry_index, ReadOnlyRoots(isolate).wasm_null());
    return;
  }
  DirectHandle<WasmInternalFunction> internal(
      CheckedCast<WasmFuncRef>(*entry)->internal(isolate), isolate);

  UpdateDispatchTableMultiple(isolate, dispatch_table, entry_index, 1,
                              internal);
  table->entries()->set(entry_index, *entry);
}

// Note: This needs to be handlified because it can call {NewWasmImportData}.
void WasmTableObject::Set(Isolate* isolate, DirectHandle<WasmTableObject> table,
                          DirectHandle<WasmDispatchTable> dispatch_table,
                          uint32_t index, DirectHandle<Object> entry) {
  // Callers need to perform bounds checks, type check, and error handling.
  DCHECK(table->is_in_bounds(index));

  // The FixedArray is addressed with int's.
  int entry_index = static_cast<int>(index);

  bool has_dispatch_table = !dispatch_table.is_identical_to(
      isolate->factory()->empty_wasm_dispatch_table());
  if (has_dispatch_table) {
    SetFunctionTableEntry(isolate, table, dispatch_table, entry_index, entry);
  } else {
    table->entries()->set(entry_index, *entry);
  }
}

DirectHandle<Object> WasmTableObject::Get(Isolate* isolate,
                                          DirectHandle<WasmTableObject> table,
                                          uint32_t index) {
  DirectHandle<FixedArray> entries(table->entries(), isolate);
  // Callers need to perform bounds checks and error handling.
  DCHECK(table->is_in_bounds(index));

  // The FixedArray is addressed with int's.
  int entry_index = static_cast<int>(index);

  DirectHandle<Object> entry(entries->get(entry_index), isolate);

  if (IsWasmNull(*entry)) return entry;
  if (IsWasmFuncRef(*entry)) return entry;
  if (!IsTuple2(*entry)) return entry;

  // {entry} is a placeholder for lazy initialization.
  DirectHandle<Tuple2> tuple = Cast<Tuple2>(entry);
  DirectHandle<WasmTrustedInstanceData> trusted_instance_data(
      CheckedCast<WasmInstanceObject>(tuple->value1())->trusted_data(isolate),
      isolate);
  int function_index = CheckedCast<Smi>(tuple->value2()).value();

  // Create a WasmInternalFunction and WasmFuncRef for the function if it does
  // not exist yet, and store it in the table.
  DirectHandle<WasmFuncRef> func_ref =
      WasmTrustedInstanceData::GetOrCreateFuncRef(
          isolate, trusted_instance_data, function_index);
  entries->set(entry_index, *func_ref);
  return func_ref;
}

void WasmTableObject::Fill(Isolate* isolate,
                           DirectHandle<WasmTableObject> table,
                           DirectHandle<WasmDispatchTable> dispatch_table,
                           uint32_t start, DirectHandle<Object> entry,
                           uint32_t count) {
  // Bounds checks must be done by the caller.
  DCHECK_LE(start, table->current_length());
  DCHECK_LE(count, table->current_length());
  DCHECK_LE(start + count, table->current_length());

  for (uint32_t i = 0; i < count; i++) {
    WasmTableObject::Set(isolate, table, dispatch_table, start + i, entry);
  }
}

bool FunctionSigMatchesTable(wasm::CanonicalTypeIndex sig_id,
                             wasm::CanonicalValueType table_type) {
  DCHECK(table_type.is_ref());
  // This code will need updating.
  DCHECK_EQ(table_type.is_shared(), SharedFlag{false});
  // When in-sandbox data is corrupted, we can't trust the statically
  // checked types; to prevent sandbox escapes, we have to verify actual
  // types before installing the dispatch table entry. There are three
  // alternative success conditions:
  // (1) Generic "funcref" tables can hold any function entry.
  if (!table_type.has_index()) {
    return table_type.generic_kind() == wasm::GenericKind::kFunc;
  }
  // (2) Most function types are expected to be final, so they can be compared
  //     cheaply by canonicalized index equality.
  wasm::CanonicalTypeIndex canonical_index = table_type.ref_index();
  if (V8_LIKELY(sig_id == canonical_index)) return true;
  // (3) In the remaining cases, perform the full subtype check.
  return wasm::GetWasmEngine()->type_canonicalizer()->IsCanonicalSubtype(
      sig_id, table_type);
}

#if V8_ENABLE_DRUMBRAKE
void InvalidateInterpreterIndirectCallCaches(
    Isolate* isolate, DirectHandle<WasmDispatchTable> dispatch_table) {
  Tagged<ProtectedWeakFixedArray> uses_raw = dispatch_table->protected_uses();
  // SANDBOX SAFETY: see comment in `WasmTableObject::Grow` (above).
  // `protected_uses` is a `ProtectedWeakFixedArray` in trusted space, which
  // is an evacuation candidate during mark-compact; the call to
  // `UpdateIndirectCallTable` may allocate and trigger GC. Without
  // conservative stack scanning (the V8 default), a raw `Tagged<>` on
  // the C++ stack would become stale, so we wrap it in a `DirectHandle`.
  DirectHandle<ProtectedWeakFixedArray> uses(uses_raw, isolate);
  int used_length = GetUsedLength(*uses);
  for (int i = kReservedSlotOffset; i < used_length; i += 2) {
    if (uses->get(i).IsCleared()) continue;
    Tagged<WasmTrustedInstanceData> instance = GetInstance(*uses, i);
    if (instance->has_interpreter_handle()) {
      int table_index = GetTableIndex(*uses, i);
      wasm::WasmInterpreterRuntime::UpdateIndirectCallTable(
          isolate, direct_handle(instance, isolate), table_index);
    }
  }
}
#endif  // V8_ENABLE_DRUMBRAKE

// static
void WasmTableObject::UpdateDispatchTable(
    Isolate* isolate, DirectHandle<WasmDispatchTable> dispatch_table,
    int entry_index, const wasm::WasmFunction* func,
    DirectHandle<WasmTrustedInstanceData> target_instance_data
#if V8_ENABLE_DRUMBRAKE
    ,
    int target_func_index
#endif  // V8_ENABLE_DRUMBRAKE
) {
  DirectHandle<TrustedObject> implicit_arg =
      func->imported
          // The function in the target instance was imported. Use its imports
          // table to look up the ref.
          ? direct_handle(TrustedCast<TrustedObject>(
                              target_instance_data->dispatch_table_for_imports()
                                  ->implicit_arg(func->func_index)),
                          isolate)
          // For wasm functions, just pass the target instance data.
          : target_instance_data;

#if V8_ENABLE_DRUMBRAKE
  if (target_func_index <
      static_cast<int>(
          target_instance_data->module()->num_imported_functions)) {
    target_func_index = target_instance_data->imported_function_indices()->get(
        target_func_index);
  }
#endif  // V8_ENABLE_DRUMBRAKE

  const WasmModule* target_module = target_instance_data->module();
  wasm::CanonicalTypeIndex sig_id =
      target_module->canonical_sig_id(func->sig_index);

  SBXCHECK(FunctionSigMatchesTable(sig_id, dispatch_table->table_type()));


  std::optional<std::shared_ptr<wasm::WasmWrapperHandle>> maybe_wrapper =
      target_instance_data->dispatch_table_for_imports()->MaybeGetWrapperHandle(
          func->func_index);
  if (maybe_wrapper) {
    dispatch_table->SetForWrapper(entry_index,
                                  CheckedCast<WasmImportData>(*implicit_arg),
                                  *maybe_wrapper, sig_id,
#if V8_ENABLE_DRUMBRAKE
                                  target_func_index,
#endif
                                  WasmDispatchTable::kExistingEntry);
#if V8_ENABLE_DRUMBRAKE
    InvalidateInterpreterIndirectCallCaches(isolate, dispatch_table);
  } else if (v8_flags.wasm_jitless) {
    DCHECK(v8_flags.wasm_jitless);
    if (Tagged<WasmImportData> import_data;
        TryCast(*implicit_arg, &import_data)) {
      dispatch_table->SetForWrapper(entry_index, import_data, {}, sig_id,
                                    target_func_index,
                                    WasmDispatchTable::kExistingEntry);
    } else {
      dispatch_table->SetForNonWrapper(
          entry_index, TrustedCast<WasmTrustedInstanceData>(*implicit_arg), {},
          sig_id, target_func_index, WasmDispatchTable::kExistingEntry);
    }

    InvalidateInterpreterIndirectCallCaches(isolate, dispatch_table);
#endif  // V8_ENABLE_DRUMBRAKE
  } else {
    dispatch_table->SetForNonWrapper(
        entry_index, CheckedCast<WasmTrustedInstanceData>(*implicit_arg),
        target_instance_data->GetCallTarget(func->func_index), sig_id,
#if V8_ENABLE_DRUMBRAKE
        target_func_index,
#endif
        WasmDispatchTable::kExistingEntry);
  }
}

namespace {
void UpdateDispatchTableForCapiFunction(
    Isolate* isolate, DirectHandle<WasmDispatchTable> dispatch_table,
    int start_index, int count, DirectHandle<WasmInternalFunction> internal) {
  const wasm::CanonicalSig* sig = internal->sig();
  DCHECK(wasm::GetTypeCanonicalizer()->Contains(sig));

  Tagged<WasmImportData> implicit_arg =
      TrustedCast<WasmImportData>(internal->implicit_arg());
  std::shared_ptr<wasm::WasmWrapperHandle> wrapper_handle;
  if (!v8_flags.wasm_jitless) {
    wrapper_handle = implicit_arg->wrapper_handle()->get();
    DCHECK_EQ(wrapper_handle->code_pointer(), internal->call_target());
  }

  SBXCHECK(FunctionSigMatchesTable(sig->index(), dispatch_table->table_type()));
  for (int i = 0; i < count; ++i) {
    dispatch_table->SetForWrapper(start_index + i, implicit_arg, wrapper_handle,
                                  sig->index(),
#if V8_ENABLE_DRUMBRAKE
                                  WasmDispatchTable::kInvalidFunctionIndex,
#endif  // V8_ENABLE_DRUMBRAKE
                                  WasmDispatchTable::kExistingEntry);
  }
#if V8_ENABLE_DRUMBRAKE
  // Invalidate cached indirect call targets in dependent interpreter instances
  // after updating the dispatch table entries.
  InvalidateInterpreterIndirectCallCaches(isolate, dispatch_table);
#endif  // V8_ENABLE_DRUMBRAKE
}
}  // namespace

// static
void WasmTableObject::SetFunctionTablePlaceholder(
    Isolate* isolate, DirectHandle<WasmTableObject> table, int entry_index,
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data,
    int func_index) {
  // Put (instance, func_index) as a Tuple2 into the entry_index.
  // The {WasmExportedFunction} will be created lazily.
  // Allocate directly in old space as the tuples are typically long-lived, and
  // we create many of them, which would result in lots of GC when initializing
  // large tables.
  // TODO(42204563): Avoid crashing if the instance object is not available.
  CHECK(trusted_instance_data->has_instance_object());
  DirectHandle<Tuple2> tuple = isolate->factory()->NewTuple2(
      direct_handle(trusted_instance_data->instance_object(), isolate),
      direct_handle(Smi::FromInt(func_index), isolate), AllocationType::kOld);
  table->entries()->set(entry_index, *tuple);
}

DirectHandle<WasmSuspendingObject> WasmSuspendingObject::New(
    Isolate* isolate, DirectHandle<JSReceiver> callable,
    MaybeDirectHandle<Map> maybe_map) {
  DirectHandle<JSFunction> suspending_ctor(
      isolate->native_context()->wasm_suspending_constructor(), isolate);
  DirectHandle<WasmSuspendingObject> suspending_obj =
      Cast<WasmSuspendingObject>(
          NewWasmJSObject(isolate, maybe_map, suspending_ctor));
  suspending_obj->set_callable(*callable);
  return suspending_obj;
}

namespace {

void SetInstanceMemory(Tagged<WasmTrustedInstanceData> trusted_instance_data,
                       std::shared_ptr<BackingStore> backing_store,
                       uint32_t memory_index) {
  DisallowHeapAllocation no_gc;
  const WasmModule* module = trusted_instance_data->module();
  const wasm::WasmMemory& memory = module->memories[memory_index];

  bool use_trap_handler = memory.bounds_checks == wasm::kTrapHandler;
  // ArrayBuffers allocated for Wasm do always have a BackingStore.
  CHECK_NOT_NULL(backing_store);
  CHECK(backing_store->is_wasm_memory());
  // Wasm modules compiled to use the trap handler don't have bounds checks,
  // so they must have a memory that has guard regions.
  // Note: This CHECK can fail when in-sandbox corruption modified a
  // WasmMemoryObject. We currently believe that this would at worst
  // corrupt the contents of other Wasm memories or ArrayBuffers, but having
  // this CHECK in release mode is nice as an additional layer of defense.
  CHECK_IMPLIES(use_trap_handler, backing_store->has_guard_regions());
  // For Wasm memories, use the actual BackingStore's start and length.
  // This allows us to use this method even when {buffer} hasn't been
  // updated yet after a {memory.grow} instruction on another thread.
  size_t byte_length = backing_store->byte_length();
  uint8_t* base_address =
      reinterpret_cast<uint8_t*>(backing_store->buffer_start());
  // We checked this before, but a malicious worker thread with an in-sandbox
  // corruption primitive could have modified it since then.
  SBXCHECK_GE(byte_length, memory.min_memory_size);
  SBXCHECK_EQ(memory.is_shared, backing_store->is_shared());

  // For shared memories, store the address of the atomic byte_length_ so that
  // JIT bounds checks and memory.size can observe dynamic growth atomically.
  Address size_or_address =
      memory.is_shared
          ? reinterpret_cast<Address>(backing_store->byte_length_address())
          : byte_length;

  trusted_instance_data->SetRawMemory(memory_index, base_address,
                                      size_or_address);

#if V8_ENABLE_DRUMBRAKE
  if (v8_flags.wasm_jitless &&
      trusted_instance_data->has_interpreter_handle()) {
    AllowHeapAllocation allow_heap;
    Isolate* isolate = Isolate::Current();
    HandleScope scope(isolate);
    wasm::WasmInterpreterRuntime::UpdateMemoryAddress(
        isolate, direct_handle(trusted_instance_data, isolate), memory_index);
  }
#endif  // V8_ENABLE_DRUMBRAKE
}

}  // namespace

DirectHandle<WasmMemoryObject> WasmMemoryObject::New(
    Isolate* isolate, MaybeDirectHandle<JSArrayBuffer> maybe_buffer,
    std::shared_ptr<BackingStore> backing_store, int maximum,
    wasm::AddressType address_type, MaybeDirectHandle<Map> maybe_map) {
  DCHECK(maximum == kNoMaximum || maximum >= 0);
  static_assert(wasm::kSpecMaxMemory32Pages <= kMaxInt);
  static_assert(wasm::kSpecMaxMemory64Pages <= kMaxInt);
  DCHECK_LE(maximum, address_type == wasm::AddressType::kI64
                         ? wasm::kSpecMaxMemory64Pages
                         : wasm::kSpecMaxMemory32Pages);
  // Note: On serialization, we set up a `WasmMemoryObject` without AB and
  // without backing store; they are created and linked later.
  size_t byte_size = backing_store ? backing_store->byte_length()
                     : !maybe_buffer.IsEmpty()
                         ? maybe_buffer.ToHandleChecked()->GetByteLength()
                         : 0;
  DirectHandle<CppGCManaged<BackingStore>> managed_backing_store =
      CppGCManaged<BackingStore>::Create(isolate, byte_size, backing_store,
                                       AllocationType::kOld);

  DirectHandle<JSFunction> memory_ctor(
      isolate->native_context()->wasm_memory_constructor(), isolate);
  DirectHandle<WasmMemoryObject> memory_object = Cast<WasmMemoryObject>(
      NewWasmJSObject(isolate, maybe_map, memory_ctor, AllocationType::kOld));
  memory_object->set_array_buffer(ReadOnlyRoots{isolate}.undefined_value());
  memory_object->set_managed_backing_store(*managed_backing_store);
  memory_object->set_maximum_pages(maximum);
  memory_object->set_address_type(address_type);
  memory_object->set_padding_for_flags_0(0);
  memory_object->set_padding_for_flags_1(0);
#if TAGGED_SIZE_8_BYTES
  memory_object->set_padding_for_flags_2(0);
#endif
  memory_object->set_instances(ReadOnlyRoots{isolate}.empty_weak_array_list());

  if (DirectHandle<JSArrayBuffer> buffer; maybe_buffer.ToHandle(&buffer)) {
    DCHECK_EQ(backing_store, buffer->GetBackingStore());
    DCHECK(!backing_store || buffer->is_shared() == backing_store->is_shared());
    WasmMemoryObject::SetNewBuffer(isolate, memory_object, buffer);
  } else if (backing_store && backing_store->is_shared()) {
    // Only Wasm memory can be shared (in contrast to asm.js memory).
    DCHECK(backing_store->is_wasm_memory());
    GlobalBackingStoreRegistry::AddSharedWasmMemoryObject(
        isolate, backing_store, memory_object);
  }

  return memory_object;
}

MaybeDirectHandle<WasmMemoryObject> WasmMemoryObject::New(
    Isolate* isolate, int initial, int maximum, SharedFlag shared,
    wasm::AddressType address_type, MaybeDirectHandle<Map> maybe_map) {
  bool has_maximum = maximum != kNoMaximum;

  int engine_maximum = address_type == wasm::AddressType::kI64
                           ? static_cast<int>(wasm::max_mem64_pages())
                           : static_cast<int>(wasm::max_mem32_pages());

  if (initial > engine_maximum) return {};

#ifdef V8_TARGET_ARCH_32_BIT
  // On 32-bit platforms we need an heuristic here to balance overall memory
  // and address space consumption.
  constexpr int kGBPages = 1024 * 1024 * 1024 / wasm::kWasmPageSize;
  // We allocate the smallest of the following sizes, but at least the initial
  // size:
  // 1) the module-defined maximum;
  // 2) 1GB;
  // 3) the engine maximum;
  int allocation_maximum = std::min(kGBPages, engine_maximum);
  int heuristic_maximum;
  if (initial > kGBPages) {
    // We always allocate at least the initial size.
    heuristic_maximum = initial;
  } else if (has_maximum) {
    // We try to reserve the maximum, but at most the allocation_maximum to
    // avoid OOMs.
    heuristic_maximum = std::min(maximum, allocation_maximum);
  } else if (shared) {
    // If shared memory has no maximum, we use the allocation_maximum as an
    // implicit maximum.
    heuristic_maximum = allocation_maximum;
  } else {
    // If non-shared memory has no maximum, we only allocate the initial size
    // and then grow with realloc.
    heuristic_maximum = initial;
  }
#else
  int heuristic_maximum =
      has_maximum ? std::min(engine_maximum, maximum) : engine_maximum;
#endif

  std::unique_ptr<BackingStore> backing_store =
      BackingStore::AllocateWasmMemory(isolate, initial, heuristic_maximum,
                                       address_type == wasm::AddressType::kI32
                                           ? WasmMemoryFlag::kWasmMemory32
                                           : WasmMemoryFlag::kWasmMemory64,
                                       shared);

  if (!backing_store) return {};

  return New(isolate, {}, std::move(backing_store), maximum, address_type,
             maybe_map);
}

void WasmMemoryObject::UseInInstance(
    Isolate* isolate, DirectHandle<WasmMemoryObject> memory,
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data,
    uint32_t memory_index_in_instance) {
  std::shared_ptr<BackingStore> backing_store =
      memory->backing_store().as_shared_ptr();
  if (trusted_instance_data->module()
          ->memories[memory_index_in_instance]
          .is_shared) {
    // Keep the shared BackingStore alive in trusted space so that
    // WasmTrustedInstanceData's raw pointer to BackingStore::byte_length_
    // cannot dangle if in-sandbox references are overwritten.
    // Pass 0 as estimated_size because the WasmMemoryObject's
    // CppGCManaged<BackingStore> already accounts for external memory.
    DirectHandle<TrustedManaged<BackingStore>> managed_backing_store =
        TrustedManaged<BackingStore>::From(isolate, 0, backing_store);
    trusted_instance_data->shared_memory_backing_stores()->set(
        memory_index_in_instance, *managed_backing_store);
  } else {
    // Shared memories always grow in place, so only non-shared memories need to
    // track their using instances for updating on grow.
    DirectHandle<WeakArrayList> instances{memory->instances(), isolate};
    MaybeObjectDirectHandle weak_instance_object =
        MaybeObjectDirectHandle::Weak(trusted_instance_data->instance_object(),
                                      isolate);
    instances = WeakArrayList::Append(isolate, instances, weak_instance_object);
    memory->set_instances(*instances);
  }
  SetInstanceMemory(*trusted_instance_data, std::move(backing_store),
                    memory_index_in_instance);
}

// static
void WasmMemoryObject::SetNewBuffer(Isolate* isolate,
                                    DirectHandle<WasmMemoryObject> memory,
                                    DirectHandle<JSArrayBuffer> new_buffer) {
  const SharedFlag is_shared = new_buffer->is_shared();
  const ResizableFlag is_resizable = new_buffer->is_resizable_by_js();
  if (is_shared) {
    if (is_resizable) {
      // GSABs read the byte length from the backing store. Fix this before
      // doing any allocation, as allocations can trigger GC and GC will fail
      // with a DCHECK if a byte length is still set.
      new_buffer->set_byte_length(0);
    }
    // Per spec, freeze the buffer. This cannot fail.
    JSReceiver::SetIntegrityLevel(isolate, new_buffer, FROZEN, kDontThrow)
        .Check();
    // Only Wasm memory can be shared, and it always has a backing store.
    std::shared_ptr<BackingStore> backing_store = new_buffer->GetBackingStore();
    DCHECK(backing_store->is_wasm_memory());
    GlobalBackingStoreRegistry::AddSharedWasmMemoryObject(
        isolate, backing_store, memory);
  }
  if (is_resizable) {
    memory->FixUpResizableArrayBuffer(*new_buffer);
  }
  memory->set_array_buffer(*new_buffer);
  // Memorize a link from the JSArrayBuffer to its owning WasmMemoryObject
  // instance.
  DirectHandle<Symbol> symbol =
      isolate->factory()->array_buffer_wasm_memory_symbol();
  Object::SetProperty(isolate, new_buffer, symbol, memory).Check();
}

void WasmMemoryObject::UpdateInstances(Isolate* isolate) {
  DisallowGarbageCollection no_gc;
  // SetInstanceMemory has an SBXCHECK for this later.
  DCHECK(!backing_store()->is_shared());
  Tagged<WeakArrayList> instances = this->instances();
  const uint32_t instances_len = instances->length().value();
  for (uint32_t i = 0; i < instances_len; ++i) {
    Tagged<MaybeObject> elem = instances->Get(i);
    if (elem.IsCleared()) continue;
    Tagged<WasmInstanceObject> instance_object =
        Cast<WasmInstanceObject>(elem.GetHeapObjectAssumeWeak());
    Tagged<WasmTrustedInstanceData> trusted_data =
        instance_object->trusted_data(isolate);
    // TODO(clemensb): Avoid the iteration by also remembering the memory index
    // if we ever see larger numbers of memories.
    Tagged<FixedArray> memory_objects = trusted_data->memory_objects();
    const uint32_t num_memories = memory_objects->length().value();
    for (uint32_t mem_idx = 0; mem_idx < num_memories; ++mem_idx) {
      if (memory_objects->get(mem_idx) == Tagged<WasmMemoryObject>(this)) {
        SetInstanceMemory(trusted_data, backing_store().as_shared_ptr(),
                          mem_idx);
      }
    }
  }
}

void WasmMemoryObject::FixUpResizableArrayBuffer(
    Tagged<JSArrayBuffer> new_buffer) {
  DCHECK(has_maximum_pages());
  DCHECK(new_buffer->is_resizable_by_js());
  DCHECK_IMPLIES(new_buffer->is_shared(),
                 new_buffer->byte_length_unchecked() == 0);
  DisallowGarbageCollection no_gc;
  // Unlike JS-created resizable buffers, Wasm memories' backing store maximum
  // may differ from the exposed maximum.
  uintptr_t max_byte_length;
  if constexpr (kSystemPointerSize == 4) {
    // The spec says the maximum number of pages for 32-bit memories is 65536,
    // which means the maximum byte size is 65536 * 65536 (= 2^32), which is
    // UINT32_MAX+1. BackingStores, ArrayBuffers, and TypedArrays represent byte
    // lengths as uintptr_t, and UINT32_MAX+1 is not representable on 32bit.
    //
    // To work around this, the ArrayBuffer's {maxByteLength} getter ignores
    // the {max_byte_length} field and recomputes the expected value.
    // This field is also referenced from other places in the code, so store the
    // expected value if possible, and in the exceptional case where it is not
    // representable, subtract one page size from it. We don't expect this hack
    // to be observable in practice, the memory would fail to grow before we
    // reach the limit.
    uint64_t max_byte_length64 =
        static_cast<uint64_t>(maximum_pages()) * wasm::kWasmPageSize;
    if (max_byte_length64 > std::numeric_limits<uintptr_t>::max()) {
      max_byte_length64 =
          std::numeric_limits<uintptr_t>::max() - wasm::kWasmPageSize;
      CHECK(new_buffer->GetBackingStore()->max_byte_length() <=
            max_byte_length64);
    }
    max_byte_length = static_cast<uintptr_t>(max_byte_length64);
  } else {
    max_byte_length = maximum_pages() * wasm::kWasmPageSize;
  }
  new_buffer->set_max_byte_length(max_byte_length);
}

// static
DirectHandle<JSArrayBuffer> WasmMemoryObject::RefreshBuffer(
    Isolate* isolate, DirectHandle<WasmMemoryObject> memory_object,
    CppGCManaged<BackingStore>::Ptr backing_store,
    std::optional<ResizableFlag> override_resizable) {
  DCHECK_EQ(backing_store.raw(), memory_object->backing_store().raw());

  DirectHandle<JSArrayBuffer> new_buffer;
  const SharedFlag bs_shared = backing_store->is_shared();
  DCHECK_IMPLIES(override_resizable.has_value(), bs_shared);
  if (bs_shared) {
    new_buffer = isolate->factory()->NewJSSharedArrayBuffer(
        backing_store.as_shared_ptr());
    if (override_resizable.has_value()) {
      new_buffer->set_is_resizable_by_js(*override_resizable);
    }
  } else {
    new_buffer = isolate->factory()->NewJSArrayBuffer(
        std::move(backing_store).as_shared_ptr());
  }
  WasmMemoryObject::SetNewBuffer(isolate, memory_object, new_buffer);
  return new_buffer;
}

// static
int32_t WasmMemoryObject::Grow(Isolate* isolate,
                               DirectHandle<WasmMemoryObject> memory_object,
                               uint32_t pages, GrowMode mode) {
  TRACE_EVENT("v8.wasm", "wasm.GrowMemory");

  CppGCManaged<BackingStore>::Ptr backing_store =
      memory_object->backing_store();
  DCHECK_NOT_NULL(backing_store);

  DirectHandle<JSArrayBuffer> maybe_old_buffer;
  const bool has_old_buffer = TryCast(
      direct_handle(memory_object->array_buffer(), isolate), &maybe_old_buffer);
  if (has_old_buffer) {
    DCHECK_EQ(maybe_old_buffer->GetBackingStore(), backing_store);
    DCHECK_EQ(maybe_old_buffer->is_shared(), backing_store->is_shared());
  }

  // Check for maximum memory size.
  // Note: The {wasm::max_mem_pages()} limit is already checked in
  // {BackingStore::CopyWasmMemory}, and is irrelevant for
  // {GrowWasmMemoryInPlace} because memory is never allocated with more
  // capacity than that limit.
  size_t old_size = backing_store->byte_length(std::memory_order_seq_cst);
  DCHECK_EQ(0, old_size % wasm::kWasmPageSize);
  size_t old_pages = old_size / wasm::kWasmPageSize;
  size_t max_pages = memory_object->is_memory64() ? wasm::max_mem64_pages()
                                                  : wasm::max_mem32_pages();
  if (memory_object->has_maximum_pages()) {
    max_pages = std::min(max_pages,
                         static_cast<size_t>(memory_object->maximum_pages()));
  }
  DCHECK_GE(max_pages, old_pages);
  if (mode == GrowMode::kGrowTo ? pages > max_pages
                                : pages > max_pages - old_pages) {
    return -1;
  }

  const bool must_grow_in_place =
      backing_store->is_shared() || backing_store->has_guard_regions() ||
      backing_store->is_resizable_by_js() || pages == 0;
  // Disallow growing unshared memories during API interrupts (such as
  // inspector pauses or debugger stepping). Growing and relocating the memory
  // backing store at this point would invalidate cached memory base pointers in
  // compiled loop code, leading to a Use-after-Free, and even in-place growth
  // of unshared memories would invalidate cached memory sizes in compiled loop
  // code.
  if (isolate->is_executing_api_interrupt() && !backing_store->is_shared() &&
      (mode == GrowMode::kGrowTo ? pages > old_pages : pages != 0)) {
    return -1;
  }
  const bool try_grow_in_place =
      must_grow_in_place || !v8_flags.stress_wasm_memory_moving;

  std::optional<size_t> result_inplace =
      try_grow_in_place ? backing_store->GrowWasmMemoryInPlace(isolate, pages,
                                                               max_pages, mode)
                        : std::nullopt;
  if (must_grow_in_place && !result_inplace.has_value()) {
    // There are different limits per platform, thus crash if the correctness
    // fuzzer is running.
    if (v8_flags.correctness_fuzzer_suppressions) {
      base::FatalNoSecurityImpact("could not grow wasm memory");
    }
    return -1;
  }

  if (mode == GrowMode::kGrowTo) {
    DCHECK(result_inplace.has_value());
    old_pages = result_inplace.value();
    if (old_pages > pages) return static_cast<int32_t>(old_pages);
    pages -= static_cast<uint32_t>(old_pages);
  }

  // Handle shared memory first.
  if (backing_store->is_shared()) {
    DCHECK(result_inplace.has_value());
    backing_store->BroadcastSharedWasmMemoryGrow(isolate);
    if (pages > 0) {
      if (has_old_buffer && !maybe_old_buffer->is_resizable_by_js()) {
        // Independent of potential concurrent grows in other threads: After we
        // grew the shared memory, broadcasting should have reset the
        // ArrayBuffer so we reallocate it on the next access to the `buffer`
        // property of the Wasm memory.
        CHECK(IsUndefined(memory_object->array_buffer()));
      }
      // Report the grown memory size rounded up to the next power of two to
      // avoid triggering too many GCs when growing memory in a loop.
      memory_object->managed_backing_store()->UpdateEstimatedSize(
          std::bit_ceil(backing_store->byte_length()), isolate);
    }
    // As {old_pages} was read racefully, we return here the synchronized
    // value provided by {GrowWasmMemoryInPlace}, to provide the atomic
    // read-modify-write behavior required by the spec.
    return static_cast<int32_t>(result_inplace.value());  // success
  }

  size_t new_pages = old_pages + pages;
  // Check for overflow (should be excluded via {max_pages} above).
  DCHECK_LE(old_pages, new_pages);

  // Check if the non-shared memory could grow in-place.
  if (result_inplace.has_value()) {
    if (has_old_buffer && maybe_old_buffer->is_resizable_by_js()) {
      maybe_old_buffer->set_byte_length(new_pages * wasm::kWasmPageSize);
    } else if (has_old_buffer) {
      JSArrayBuffer::Detach(maybe_old_buffer, true).Check();
      memory_object->set_array_buffer(ReadOnlyRoots{isolate}.undefined_value());
    }
    memory_object->UpdateInstances(isolate);
    DCHECK_EQ(result_inplace.value(), old_pages);
    if (pages > 0) {
      // Report the grown memory size rounded up to the next power of two to
      // avoid triggering too many GCs when growing memory in a loop.
      memory_object->managed_backing_store()->UpdateEstimatedSize(
          std::bit_ceil(backing_store->byte_length()), isolate);
    }
    return static_cast<int32_t>(result_inplace.value());  // success
  }
  DCHECK(!has_old_buffer || !maybe_old_buffer->is_resizable_by_js());

  // We should only try growing by copying if we actually grow.
  DCHECK_LT(old_pages, new_pages);

  // Try allocating a new backing store and copying.
  // To avoid overall quadratic complexity of many small grow operations, we
  // grow by at least 0.5 MB + 12.5% of the existing memory size.
  // These numbers are kept small because we must be careful about address
  // space consumption on 32-bit platforms.
  size_t min_growth = old_pages + 8 + (old_pages >> 3);
  // First apply {min_growth}, then {max_pages}. The order is important, because
  // {min_growth} can be bigger than {max_pages}, and in that case we want to
  // cap to {max_pages}.
  size_t new_capacity = std::min(max_pages, std::max(new_pages, min_growth));
  DCHECK_LE(new_pages, new_capacity);
  std::unique_ptr<BackingStore> new_backing_store =
      backing_store->CopyWasmMemory(isolate, new_pages, new_capacity,
                                    memory_object->is_memory64()
                                        ? WasmMemoryFlag::kWasmMemory64
                                        : WasmMemoryFlag::kWasmMemory32);
  if (!new_backing_store) {
    // Crash on out-of-memory if the correctness fuzzer is running.
    if (v8_flags.correctness_fuzzer_suppressions) {
      base::FatalNoSecurityImpact("could not grow wasm memory");
    }
    // Set the non-determinism flag in the WasmEngine.
    wasm::WasmEngine::set_had_nondeterminism();
    return -1;
  }

  DCHECK_EQ(backing_store.raw(), memory_object->backing_store().raw());
  size_t new_byte_length = new_backing_store->byte_length();
  // Report the grown memory size rounded up to the next power of two to avoid
  // triggering too many GCs when growing memory in a loop.
  memory_object->managed_backing_store()->SetManagedObject(
      std::move(new_backing_store), isolate, std::bit_ceil(new_byte_length));

  if (has_old_buffer) {
    JSArrayBuffer::Detach(maybe_old_buffer, true).Check();
    memory_object->set_array_buffer(ReadOnlyRoots{isolate}.undefined_value());
  }
  memory_object->UpdateInstances(isolate);

  return static_cast<int32_t>(old_pages);  // success
}

// static
DirectHandle<JSArrayBuffer> WasmMemoryObject::GetArrayBuffer(
    Isolate* isolate, DirectHandle<WasmMemoryObject> memory_object) {
  DirectHandle<JSArrayBuffer> buffer;
  if (!TryCast(direct_handle(memory_object->array_buffer(), isolate),
               &buffer)) {
    buffer =
        RefreshBuffer(isolate, memory_object, memory_object->backing_store());
  } else if (buffer->is_shared() && !buffer->is_resizable_by_js()) {
    // Shared memories may grow on another thread before this isolate handles
    // the GROW_SHARED_MEMORY interrupt. Check the backing store's atomic byte
    // length directly so we never return a stale fixed-length buffer.
    CppGCManaged<BackingStore>::Ptr backing_store =
        memory_object->backing_store();
    if (buffer->byte_length() !=
        backing_store->byte_length(std::memory_order_seq_cst)) {
      buffer = RefreshBuffer(isolate, memory_object, std::move(backing_store));
    }
  }

  DCHECK_EQ(memory_object->backing_store(), buffer->GetBackingStore());
  DCHECK_EQ(memory_object->backing_store()->is_shared(), buffer->is_shared());
  DCHECK_EQ(memory_object->backing_store()->is_resizable_by_js().value(),
            !buffer->is_shared() && buffer->is_resizable_by_js());
  return buffer;
}

// static
DirectHandle<JSArrayBuffer> WasmMemoryObject::ChangeArrayBufferResizability(
    Isolate* isolate, DirectHandle<WasmMemoryObject> memory_object,
    ResizableFlag new_resizability) {
  i::DirectHandle<i::JSArrayBuffer> buffer;
  if (TryCast(direct_handle(memory_object->array_buffer(), isolate), &buffer) &&
      buffer->is_resizable_by_js() == new_resizability) {
    if (!buffer->is_shared() || buffer->is_resizable_by_js() ||
        buffer->byte_length() == memory_object->backing_store()->byte_length(
                                     std::memory_order_seq_cst)) {
      // The existing AB meets the requirement.
      return buffer;
    }
  }

  CppGCManaged<BackingStore>::Ptr backing_store =
      memory_object->backing_store();
  // For shared memory the flag on the backing store is not authoritative.
  // Since the AB is never detached, we just update the AB and use that as the
  // authoritative source of resizability.
  DCHECK_IMPLIES(backing_store->is_shared(),
                 !backing_store->is_resizable_by_js());
  if (backing_store->is_shared()) {
    return RefreshBuffer(isolate, memory_object, std::move(backing_store),
                         new_resizability);
  }
  // Potentially update the bit on the backing store and detach the old buffer.
  if (backing_store->is_resizable_by_js() != new_resizability) {
    backing_store->MakeWasmMemoryResizableByJS(new_resizability);
    if (!buffer.is_null()) JSArrayBuffer::Detach(buffer, true).Check();
  }

  // Finally make a new buffer which uses the potentially updated bit on the
  // backing store.
  return RefreshBuffer(isolate, memory_object, std::move(backing_store));
}

// static
MaybeDirectHandle<WasmGlobalObject> WasmGlobalObject::New(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
    MaybeDirectHandle<WasmGlobalObject::BufferType> maybe_buffer,
    wasm::ValueType type, int32_t offset, bool is_mutable,
    MaybeDirectHandle<Map> maybe_map) {
  DirectHandle<JSFunction> global_ctor(
      isolate->native_context()->wasm_global_constructor(), isolate);

  static constexpr int kMinRefOffsetFromTaggedBuffer =
      FixedArray::OffsetOfElementAt(0) - kHeapObjectTag;
  static constexpr int kMinNumOffsetFromTaggedBuffer =
      ByteArray::OffsetOfElementAt(0) - kHeapObjectTag;

  DirectHandle<WasmGlobalObject::BufferType> buffer;
  if (!maybe_buffer.ToHandle(&buffer)) {
    // If no buffer was provided, create one.
    CHECK_EQ(0, offset);
    if (type.is_ref()) {
      offset = kMinRefOffsetFromTaggedBuffer;
      buffer = isolate->factory()->NewFixedArray(1, AllocationType::kOld);
    } else {
      offset = kMinNumOffsetFromTaggedBuffer;
      DirectHandle<ByteArray> byte_buffer = isolate->factory()->NewByteArray(
          type.value_kind_size(), AllocationType::kOld);
      std::fill(byte_buffer->begin(), byte_buffer->end(), 0);
      buffer = byte_buffer;
    }
  }

  // `offset` needs to be within the data part of `buffer`.
  DCHECK_LE(type.is_ref() ? kMinRefOffsetFromTaggedBuffer
                          : kMinNumOffsetFromTaggedBuffer,
            offset);
  DCHECK_LE(offset + type.value_kind_size(), buffer->Size() - kHeapObjectTag);

  DirectHandle<WasmGlobalObject> global_obj =
      Cast<WasmGlobalObject>(NewWasmJSObject(isolate, maybe_map, global_ctor));
  {
    // Disallow GC until all fields have acceptable types.
    DisallowGarbageCollection no_gc;
    if (!trusted_data.is_null()) {
      global_obj->set_trusted_data(*trusted_data);
    } else {
      global_obj->clear_trusted_data();
    }
    global_obj->set_unsafe_type(type);
    global_obj->set_offset(offset);
    global_obj->set_is_mutable(is_mutable);
    global_obj->set_buffer(*buffer);
  }

  return global_obj;
}

void ImportedFunctionEntry::SetWasmToWrapper(
    Isolate* isolate, DirectHandle<JSReceiver> callable,
    std::shared_ptr<wasm::WasmWrapperHandle> wrapper_handle,
    wasm::Suspend suspend, const wasm::CanonicalSig* sig) {
#if V8_ENABLE_DRUMBRAKE
  if (v8_flags.wasm_jitless) {
    // Ignores wrapper_handle.
    DirectHandle<WasmImportData> import_data =
        isolate->factory()->NewWasmImportData(callable, suspend,
                                              importing_instance_data_, sig);
    {
      DisallowGarbageCollection no_gc;
      importing_instance_data_->dispatch_table_for_imports()->SetForWrapper(
          index_, *import_data, {}, -1, WasmDispatchTable::kExistingEntry);
    }
    importing_instance_data_->imported_function_indices()->set(index_, -1);
    return;
  }
#endif  // V8_ENABLE_DRUMBRAKE

  TRACE_IFT("Import callable 0x%" PRIxPTR "[%d] = {callable=0x%" PRIxPTR
            ", target=%p}\n",
            importing_instance_data_->ptr(), index_, callable->ptr(),
            wrapper_handle->has_code()
                ? nullptr
                : wrapper_handle->code()->instructions().begin());

#if DEBUG
  if (wrapper_handle->has_code()) {
    DCHECK(wrapper_handle->code()->kind() == wasm::WasmCode::kWasmToJsWrapper ||
           wrapper_handle->code()->kind() ==
               wasm::WasmCode::kWasmToCapiWrapper);
    DCHECK_EQ(wrapper_handle->code()->signature_hash(), sig->signature_hash());
  }
#endif  // DEBUG

  DirectHandle<WasmImportData> import_data =
      isolate->factory()->NewWasmImportData(callable, suspend,
                                            importing_instance_data_, sig);

  DisallowGarbageCollection no_gc;
  Tagged<WasmDispatchTableForImports> dispatch_table =
      importing_instance_data_->dispatch_table_for_imports();

  dispatch_table->SetForWrapper(index_, *import_data, std::move(wrapper_handle),
#if V8_ENABLE_DRUMBRAKE
                                WasmDispatchTable::kInvalidFunctionIndex,
#endif  // V8_ENABLE_DRUMBRAKE
                                WasmDispatchTable::kNewEntry);
}

void ImportedFunctionEntry::SetReexportedJSFunction(
    Tagged<WasmImportData> import_data,
    std::shared_ptr<wasm::WasmWrapperHandle> wrapper_handle) {
  DCHECK(!v8_flags.wasm_jitless);
  DCHECK_NOT_NULL(wrapper_handle);

  TRACE_IFT("Import re-exported callable 0x%" PRIxPTR
            "[%d] = {import_data=0x%" PRIxPTR ", target=%p}\n",
            importing_instance_data_->ptr(), index_, import_data.ptr(),
            wrapper_handle->has_code()
                ? wrapper_handle->code()->instructions().begin()
                : nullptr);

#if DEBUG
  if (wrapper_handle->has_code()) {
    DCHECK(wrapper_handle->code()->kind() == wasm::WasmCode::kWasmToJsWrapper ||
           wrapper_handle->code()->kind() ==
               wasm::WasmCode::kWasmToCapiWrapper);
    DCHECK_EQ(wrapper_handle->code()->signature_hash(),
              import_data->sig()->signature_hash());
  }
#endif  // DEBUG

  DisallowGarbageCollection no_gc;
  importing_instance_data_->dispatch_table_for_imports()->SetForWrapper(
      index_, import_data, std::move(wrapper_handle),
#if V8_ENABLE_DRUMBRAKE
      WasmDispatchTable::kInvalidFunctionIndex,
#endif  // V8_ENABLE_DRUMBRAKE
      WasmDispatchTable::kNewEntry);
}

void ImportedFunctionEntry::SetWasmToWasm(
    Tagged<WasmTrustedInstanceData> target_instance_data,
    WasmCodePointer call_target
#if V8_ENABLE_DRUMBRAKE
    ,
    int exported_function_index
#endif  // V8_ENABLE_DRUMBRAKE
) {
  TRACE_IFT("Import Wasm 0x%" PRIxPTR "[%d] = {target_instance_data=0x%" PRIxPTR
            ", target=0x%" PRIxPTR "}\n",
            importing_instance_data_->ptr(), index_, target_instance_data.ptr(),
            wasm::GetProcessWideWasmCodePointerTable()
                ->GetEntrypointWithoutSignatureCheck(call_target));
  DisallowGarbageCollection no_gc;
  Tagged<WasmDispatchTableForImports> dispatch_table =
      importing_instance_data_->dispatch_table_for_imports();
  dispatch_table->SetForNonWrapper(index_, target_instance_data, call_target,
#if V8_ENABLE_DRUMBRAKE
                                   WasmDispatchTable::kInvalidFunctionIndex,
#endif  // V8_ENABLE_DRUMBRAKE
                                   WasmDispatchTable::kExistingEntry);

#if V8_ENABLE_DRUMBRAKE
  importing_instance_data_->imported_function_indices()->set(
      index_, exported_function_index);
#endif  // V8_ENABLE_DRUMBRAKE
}

// Returns an empty Tagged<Object>() if no callable is available, a JSReceiver
// otherwise.
Tagged<Object> ImportedFunctionEntry::maybe_callable() {
  Tagged<Object> data = implicit_arg();
  if (!Is<WasmImportData>(data)) return Tagged<Object>();
  Tagged<WasmImportData> import_data = TrustedCast<WasmImportData>(data);
  return import_data->callable();
}

Tagged<JSReceiver> ImportedFunctionEntry::callable() {
  return Cast<JSReceiver>(
      TrustedCast<WasmImportData>(implicit_arg())->callable());
}

Tagged<Object> ImportedFunctionEntry::implicit_arg() {
  return importing_instance_data_->dispatch_table_for_imports()->implicit_arg(
      index_);
}

WasmCodePointer ImportedFunctionEntry::target() {
  return importing_instance_data_->dispatch_table_for_imports()->target(index_);
}

#if V8_ENABLE_DRUMBRAKE
int ImportedFunctionEntry::function_index_in_called_module() {
  return importing_instance_data_->imported_function_indices()->get(index_);
}
#endif  // V8_ENABLE_DRUMBRAKE

// static
constexpr decltype(WasmTrustedInstanceData::kTaggedFieldOffsets)
    WasmTrustedInstanceData::kTaggedFieldOffsets;
// static
constexpr decltype(WasmTrustedInstanceData::kTaggedFieldNames)
    WasmTrustedInstanceData::kTaggedFieldNames;
// static
constexpr decltype(WasmTrustedInstanceData::kProtectedFieldOffsets)
    WasmTrustedInstanceData::kProtectedFieldOffsets;
// static
constexpr decltype(WasmTrustedInstanceData::kProtectedFieldNames)
    WasmTrustedInstanceData::kProtectedFieldNames;

void WasmTrustedInstanceData::SetRawMemory(uint32_t memory_index,
                                           uint8_t* mem_start,
                                           Address size_or_address) {
  CHECK_LT(memory_index, module()->memories.size());

  if (!module()->memories[memory_index].is_shared) {
    CHECK_LE(size_or_address, module()->memories[memory_index].is_memory64()
                                  ? wasm::max_mem64_bytes()
                                  : wasm::max_mem32_bytes());
  } else {
    CHECK_NE(size_or_address, kNullAddress);
    CHECK(IsAligned(size_or_address, alignof(size_t)));
    // Verify that the shared BackingStore is kept alive in trusted space.
    CHECK_LT(memory_index, shared_memory_backing_stores()->length().value());
    Tagged<Object> backing_store_obj =
        shared_memory_backing_stores()->get(memory_index);
    CHECK_EQ(size_or_address,
             reinterpret_cast<Address>(
                 TrustedCast<TrustedManaged<BackingStore>>(backing_store_obj)
                     ->raw(DisallowGarbageCollection{})
                     ->byte_length_address()));
  }
  // All memory bases and sizes (or addresses of atomic sizes for shared
  // memories) are stored in a TrustedFixedAddressArray.
  Tagged<TrustedFixedAddressArray> bases_and_sizes = memory_bases_and_sizes();
  bases_and_sizes->set(memory_index * 2, reinterpret_cast<Address>(mem_start));
  bases_and_sizes->set(memory_index * 2 + 1, size_or_address);
  // Memory 0 has fast-access fields.
  if (memory_index == 0) {
    set_memory0_start(mem_start);
    set_memory0_size_or_address(size_or_address);
  }
}

#if V8_ENABLE_DRUMBRAKE
#endif  // V8_ENABLE_DRUMBRAKE

DirectHandle<WasmTrustedInstanceData> WasmTrustedInstanceData::New(
    Isolate* isolate, DirectHandle<WasmModuleObject> module_object,
    std::shared_ptr<wasm::NativeModule> native_module,
    MaybeDirectHandle<Map> maybe_instance_map) {
  // We don't read the NativeModule from the WasmModuleObject here to guard
  // against swapping attacks.
  DCHECK_EQ(native_module.get(), module_object->native_module().raw());

  // Do first allocate all objects that will be stored in instance fields,
  // because otherwise we would have to allocate when the instance is not fully
  // initialized yet, which can lead to heap verification errors.
  const WasmModule* module = native_module->module();

  uint32_t num_imported_functions = module->num_imported_functions;
  DirectHandle<WasmDispatchTableForImports> dispatch_table_for_imports =
      isolate->factory()->NewWasmDispatchTableForImports(
          num_imported_functions);
  DirectHandle<FixedArray> well_known_imports =
      isolate->factory()->NewFixedArray(num_imported_functions,
                                        AllocationType::kYoung);

  DirectHandle<FixedArray> func_refs =
      isolate->factory()->NewFixedArrayWithZeroes(
          static_cast<uint32_t>(module->functions.size()),
          AllocationType::kYoung);

  uint32_t num_imported_mutable_globals = module->num_imported_mutable_globals;
  DirectHandle<FixedArray> imported_mutable_globals_buffers = FixedArray::New(
      isolate, num_imported_mutable_globals, AllocationType::kYoung);
  DirectHandle<FixedUInt32Array> imported_mutable_globals_offsets =
      FixedUInt32Array::New(isolate, num_imported_mutable_globals,
                            AllocationType::kYoung);

  DirectHandle<TrustedPodArray<wasm::WireBytesRef>> data_segments =
      TrustedPodArray<wasm::WireBytesRef>::New(
          isolate, module->num_declared_data_segments);

#if V8_ENABLE_DRUMBRAKE
  DirectHandle<FixedInt32Array> imported_function_indices =
      FixedInt32Array::New(isolate, num_imported_functions);
#endif  // V8_ENABLE_DRUMBRAKE

  static_assert(wasm::kV8MaxWasmMemories < kMaxInt / 2);
  uint32_t num_memories = static_cast<uint32_t>(module->memories.size());
  DirectHandle<FixedArray> memory_objects =
      isolate->factory()->NewFixedArray(num_memories, AllocationType::kYoung);
  DirectHandle<TrustedFixedAddressArray> memory_bases_and_sizes =
      TrustedFixedAddressArray::New(isolate, 2 * num_memories);

  // TODO(clemensb): Should we have singleton empty dispatch table in the
  // trusted space?
  DirectHandle<WasmDispatchTable> empty_dispatch_table =
      isolate->factory()->NewWasmDispatchTable(0, wasm::kWasmFuncRef);
  DirectHandle<ProtectedFixedArray> empty_protected_fixed_array =
      isolate->factory()->empty_protected_fixed_array();
  bool has_shared_memory = std::any_of(
      module->memories.begin(), module->memories.end(),
      [](const wasm::WasmMemory& mem) { return mem.is_shared.value(); });
  DirectHandle<ProtectedFixedArray> shared_memory_backing_stores =
      has_shared_memory
          ? isolate->factory()->NewProtectedFixedArray(num_memories)
          : empty_protected_fixed_array;

  // Use the same memory estimate as the (untrusted) Managed in
  // WasmModuleObject. This is not security critical, and we at least always
  // read the memory estimation of *some* NativeModule here.
  size_t estimated_size =
      module_object->managed_native_module()->estimated_size();
  DirectHandle<TrustedManaged<wasm::NativeModule>>
      trusted_managed_native_module = TrustedManaged<wasm::NativeModule>::From(
          isolate, estimated_size, native_module);

  // Now allocate the WasmTrustedInstanceData.
  // During this step, no more allocations should happen because the instance is
  // incomplete yet, so we should not trigger heap verification at this point.
  DirectHandle<WasmTrustedInstanceData> trusted_data =
      isolate->factory()->NewWasmTrustedInstanceData();
  {
    DisallowHeapAllocation no_gc;

    // Some constants:
    uint8_t* empty_backing_store_buffer =
        reinterpret_cast<uint8_t*>(EmptyBackingStoreBuffer());
    ReadOnlyRoots ro_roots{isolate};
    Tagged<FixedArray> empty_fixed_array = ro_roots.empty_fixed_array();

    trusted_data->set_untagged_globals_buffer(ro_roots.empty_byte_array());
    trusted_data->set_tagged_globals_buffer(ro_roots.empty_fixed_array());
    trusted_data->set_tables(ro_roots.empty_fixed_array());
    trusted_data->set_dispatch_table_for_imports(*dispatch_table_for_imports);
    trusted_data->set_imported_mutable_globals_buffers(
        *imported_mutable_globals_buffers);
    trusted_data->set_imported_mutable_globals_offsets(
        *imported_mutable_globals_offsets);
    trusted_data->set_dispatch_table0(*empty_dispatch_table);
    trusted_data->set_dispatch_tables(*empty_protected_fixed_array);
    trusted_data->set_data_segments(*data_segments);
    trusted_data->set_element_segments(empty_fixed_array);
    trusted_data->set_managed_native_module(*trusted_managed_native_module);
#if V8_ENABLE_DRUMBRAKE
    trusted_data->set_imported_function_indices(*imported_function_indices);
    // The interpreter handle is created lazily on first interpretation.
    trusted_data->clear_interpreter_handle();
#endif  // V8_ENABLE_DRUMBRAKE
    trusted_data->set_native_context(*isolate->native_context());
    trusted_data->set_jump_table_start(native_module->jump_table_start());
    trusted_data->set_hook_on_function_call_address(
        isolate->debug()->hook_on_function_call_address());
    trusted_data->set_managed_object_maps(
        *isolate->factory()->empty_fixed_array());
    trusted_data->set_well_known_imports(*well_known_imports);
    trusted_data->set_func_refs(*func_refs);
    trusted_data->set_feedback_vectors(
        *isolate->factory()->empty_fixed_array());
    trusted_data->set_tiering_budget_array(
        native_module->tiering_budget_array());
    trusted_data->set_break_on_entry(module_object->script()->break_on_entry());
    trusted_data->InitDataSegmentArrays(native_module.get());
    trusted_data->set_memory0_start(empty_backing_store_buffer);
    trusted_data->set_memory0_size_or_address(0);
    trusted_data->set_memory_objects(*memory_objects);
    trusted_data->set_memory_bases_and_sizes(*memory_bases_and_sizes);
    trusted_data->set_shared_memory_backing_stores(
        *shared_memory_backing_stores);

    for (uint32_t i = 0; i < num_memories; ++i) {
      memory_bases_and_sizes->set(
          2 * i, reinterpret_cast<Address>(empty_backing_store_buffer));
      memory_bases_and_sizes->set(2 * i + 1, 0);
    }
  }

  // Publish WasmTrustedInstanceData now that all body fields are fully
  // initialized.
  trusted_data->Publish(isolate);

  // Allocate the WasmInstanceObject (JS wrapper).
  DirectHandle<JSFunction> instance_cons(
      isolate->native_context()->wasm_instance_constructor(), isolate);
  DirectHandle<WasmInstanceObject> instance_object =
      Cast<WasmInstanceObject>(NewWasmJSObject(
          isolate, maybe_instance_map, instance_cons, AllocationType::kOld));
  instance_object->set_trusted_data(*trusted_data);
  instance_object->set_module_object(*module_object);
  trusted_data->set_instance_object(*instance_object);

  return trusted_data;
}

void WasmTrustedInstanceData::InitDataSegmentArrays(
    const wasm::NativeModule* native_module) {
  const WasmModule* module = native_module->module();
  uint32_t num_data_segments = module->num_declared_data_segments;
  // The number of declared data segments will be zero if there is no DataCount
  // section. These arrays will not be allocated nor initialized in that case,
  // since they cannot be used (since the validator checks that number of
  // declared data segments when validating the memory.init and memory.drop
  // instructions).
  DCHECK(num_data_segments == 0 ||
         num_data_segments == module->data_segments.size());
  for (uint32_t i = 0; i < num_data_segments; ++i) {
    const wasm::WasmDataSegment& segment = module->data_segments[i];
    // Set the active segments to being already dropped, since memory.init on
    // a dropped passive segment and an active segment have the same
    // behavior.
    uint32_t length = segment.active ? 0 : segment.source.length();
    data_segments()->set(i,
                         wasm::WireBytesRef{segment.source.offset(), length});
  }
}

WasmCodePointer WasmTrustedInstanceData::GetCallTarget(uint32_t func_index) {
  wasm::NativeModule* native_module = this->native_module();
  SBXCHECK_BOUNDS(func_index, native_module->num_functions());
  if (func_index < native_module->num_imported_functions()) {
    return dispatch_table_for_imports()->target(func_index);
  }

  if (v8_flags.wasm_jitless) {
    return wasm::kInvalidWasmCodePointer;
  }

  return native_module->GetCodePointerHandle(func_index);
}

// static
bool WasmTrustedInstanceData::CopyTableEntries(
    Isolate* isolate,
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data,
    uint32_t table_dst_index, uint32_t table_src_index, uint32_t dst,
    uint32_t src, uint32_t count) {
  const uint32_t table_len = trusted_instance_data->tables()->length().value();
  CHECK_LT(table_dst_index, table_len);
  CHECK_LT(table_src_index, table_len);
  auto table_dst =
      direct_handle(Cast<WasmTableObject>(
                        trusted_instance_data->tables()->get(table_dst_index)),
                    isolate);
  auto table_src =
      direct_handle(Cast<WasmTableObject>(
                        trusted_instance_data->tables()->get(table_src_index)),
                    isolate);
  uint32_t max_dst = table_dst->current_length();
  uint32_t max_src = table_src->current_length();
  bool copy_backward = src < dst;
  if (!base::IsInBounds(dst, count, max_dst) ||
      !base::IsInBounds(src, count, max_src)) {
    return false;
  }

  // no-op
  if ((dst == src && table_dst_index == table_src_index) || count == 0) {
    return true;
  }

  DirectHandle<WasmDispatchTable> dispatch_table(
      trusted_instance_data->dispatch_table(table_dst_index), isolate);
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t src_index = copy_backward ? (src + count - i - 1) : src + i;
    uint32_t dst_index = copy_backward ? (dst + count - i - 1) : dst + i;
    auto value = WasmTableObject::Get(isolate, table_src, src_index);
    WasmTableObject::Set(isolate, table_dst, dispatch_table, dst_index, value);
  }
  return true;
}

// static
std::optional<MessageTemplate> WasmTrustedInstanceData::InitTableEntries(
    Isolate* isolate,
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data,
    uint32_t table_index, uint32_t segment_index, uint32_t dst, uint32_t src,
    uint32_t count) {
  DirectHandle<WasmTableObject> table_object(
      Cast<WasmTableObject>(trusted_instance_data->tables()->get(table_index)),
      isolate);

  // If needed, try to lazily initialize the element segment.
  std::optional<MessageTemplate> opt_error = wasm::InitializeElementSegment(
      isolate, trusted_instance_data, segment_index);
  if (opt_error.has_value()) return opt_error;

  DirectHandle<FixedArray> elem_segment(
      Cast<FixedArray>(
          trusted_instance_data->element_segments()->get(segment_index)),
      isolate);
  if (!base::IsInBounds<uint64_t>(dst, count, table_object->current_length())) {
    return {MessageTemplate::kWasmTrapTableOutOfBounds};
  }
  if (!base::IsInBounds<uint64_t>(src, count, elem_segment->length().value())) {
    return {MessageTemplate::kWasmTrapElementSegmentOutOfBounds};
  }
  DirectHandle<WasmDispatchTable> dispatch_table(
      trusted_instance_data->dispatch_table(table_index), isolate);
  for (size_t i = 0; i < count; i++) {
    WasmTableObject::Set(
        isolate, table_object, dispatch_table, static_cast<int>(dst + i),
        direct_handle(elem_segment->get(static_cast<int>(src + i)), isolate));
  }

  return {};
}

bool WasmTrustedInstanceData::try_get_func_ref(int index,
                                               Tagged<WasmFuncRef>* result) {
  Tagged<Object> val = func_refs()->get(index);
  if (IsSmi(val)) return false;
  *result = Cast<WasmFuncRef>(val);
  return true;
}

namespace {

V8_INLINE DirectHandle<WasmExportedFunction> CreateExportedFunction(
    Isolate* isolate, int function_index, DirectHandle<WasmFuncRef> func_ref,
    DirectHandle<WasmInternalFunction> internal_function,
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data) {
  DCHECK_EQ(func_ref->internal(isolate), *internal_function);

  const wasm::CanonicalSig* sig = internal_function->sig();
  DirectHandle<Code> wrapper_code =
      WasmExportedFunction::GetWrapper(isolate, sig);
  int arity = static_cast<int>(sig->parameter_count());
  return WasmExportedFunction::New(isolate, trusted_instance_data, func_ref,
                                   internal_function, arity, wrapper_code,
                                   function_index);
}

}  // namespace

DirectHandle<WasmFuncRef> WasmTrustedInstanceData::GetOrCreateFuncRef(
    Isolate* isolate,
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data,
    int function_index, wasm::PrecreateExternal precreate_external) {
  SBXCHECK_BOUNDS(function_index,
                  trusted_instance_data->module()->functions.size());
  Tagged<WasmFuncRef> existing_func_ref;
  if (trusted_instance_data->try_get_func_ref(function_index,
                                              &existing_func_ref)) {
    // Note: if {precreate_external}, we could add a check here that the
    // WasmExportedFunction exists as well. It's fine to skip that check on
    // this fast path, as {GetOrCreateExternal} will do what's necessary.
    return direct_handle(existing_func_ref, isolate);
  }

  const WasmModule* module = trusted_instance_data->module();
  bool is_import =
      function_index < static_cast<int>(module->num_imported_functions);
  wasm::ModuleTypeIndex sig_id = module->functions[function_index].sig_index;
  DirectHandle<TrustedObject> implicit_arg =
      is_import ? direct_handle(
                      TrustedCast<TrustedObject>(
                          trusted_instance_data->dispatch_table_for_imports()
                              ->implicit_arg(function_index)),
                      isolate)
                : trusted_instance_data;
  wasm::CanonicalTypeIndex canonical_sig_id = module->canonical_sig_id(sig_id);
  const wasm::CanonicalSig* sig =
      wasm::GetTypeCanonicalizer()->LookupFunctionSignature(canonical_sig_id);

  // Imported Wasm functions and re-exported JS functions from another instance
  // should always have a cached func ref. Recreating the `WasmInternalFunction`
  // below does not work for them because `function_index` is an import index in
  // `trusted_instance_data`, which cannot be interpreted in the context of
  // another `WasmTrustedInstanceData`.
  if (is_import) {
    Tagged<WasmImportData> import_data;
    SBXCHECK(TryCast<WasmImportData>(*implicit_arg, &import_data) &&
             import_data->has_importing_instance_data() &&
             import_data->importing_instance_data() == *trusted_instance_data &&
             import_data->sig() == sig);
  }

  // TODO(14034): Create funcref RTTs lazily?
  DirectHandle<Map> rtt{
      Cast<Map>(
          trusted_instance_data->managed_object_maps()->get(sig_id.index)),
      isolate};

  // Reuse the call target of the instance. In case of import wrappers, the
  // wrapper will automatically get tiered up together since it will use the
  // same CPT entry.
  DirectHandle<WasmInternalFunction> internal_function =
      isolate->factory()->NewWasmInternalFunction(
          implicit_arg, function_index,
          trusted_instance_data->GetCallTarget(function_index), sig);
  DirectHandle<WasmFuncRef> func_ref =
      isolate->factory()->NewWasmFuncRef(internal_function, rtt);
  trusted_instance_data->func_refs()->set(function_index, *func_ref);

  if (precreate_external == wasm::kPrecreateExternal) {
    CreateExportedFunction(isolate, function_index, func_ref, internal_function,
                           trusted_instance_data);
  }

  return func_ref;
}

bool WasmInternalFunction::try_get_external(Tagged<JSFunction>* result) {
  if (IsUndefined(external())) return false;
  *result = Cast<JSFunction>(external());
  return true;
}

// static
DirectHandle<JSFunction> WasmInternalFunction::GetOrCreateExternal(
    DirectHandle<WasmInternalFunction> internal) {
  Isolate* isolate = Isolate::Current();

  Tagged<JSFunction> existing_external;
  if (internal->try_get_external(&existing_external)) {
    return direct_handle(existing_external, isolate);
  }

  // {this} can either be:
  // - a defined function, i.e. {implicit_arg()} is a WasmTrustedInstanceData,
  // - or an imported callable, i.e. {implicit_arg()} is a WasmImportData which
  //   refers to the importing instance.
  // It cannot be a C API function as for those, the external function is set at
  // creation.
  DirectHandle<WasmTrustedInstanceData> instance_data{internal->instance_data(),
                                                      isolate};
  int function_index = internal->function_index();

  DirectHandle<WasmFuncRef> func_ref{
      Cast<WasmFuncRef>(instance_data->func_refs()->get(function_index)),
      isolate};

  return CreateExportedFunction(isolate, function_index, func_ref, internal,
                                instance_data);
}

// static
DirectHandle<Code> WasmExportedFunction::GetWrapper(
    Isolate* isolate, const wasm::CanonicalSig* sig) {
#if V8_ENABLE_DRUMBRAKE
  if (v8_flags.wasm_jitless) {
    return isolate->builtins()->code_handle(
        Builtin::kJSToWasmInterpreterWrapper);
  }
#endif  // V8_ENABLE_DRUMBRAKE
  Tagged<Code> entry = wasm::WasmExportWrapperCache::Get(isolate, sig->index());
  if (!entry.is_null()) {
    return direct_handle(entry, isolate);
  }
  if (wasm::CanUseGenericJsToWasmWrapper(sig)) {
    if (v8_flags.stress_wasm_stack_switching) {
      return isolate->builtins()->code_handle(Builtin::kWasmStressSwitch);
    }
    return isolate->builtins()->code_handle(Builtin::kJSToWasmWrapper);
  }
  // Otherwise compile a wrapper.
  DirectHandle<Code> compiled =
      wasm::JSToWasmWrapperCompilationUnit::CompileJSToWasmWrapper(isolate,
                                                                   sig);
  // This should have added an entry in the per-isolate cache.
  DCHECK_EQ(*compiled,
            wasm::WasmExportWrapperCache::Get(isolate, sig->index()));
  return compiled;
}

Address WasmTrustedInstanceData::GetGlobalStorage(
    const wasm::WasmGlobal& global, const DisallowGarbageCollection&) {
  if (global.mutability && global.imported) {
    Tagged<WasmGlobalObject::BufferType> buffer =
        Cast<WasmGlobalObject::BufferType>(
            imported_mutable_globals_buffers()->get(
                global.mutable_imported_global_index));
    uint32_t offset = imported_mutable_globals_offsets()->get(
        global.mutable_imported_global_index);
    return buffer.ptr() + offset;
  }

  Address buffer = global.type.is_ref() ? tagged_globals_buffer().address()
                                        : untagged_globals_buffer().address();
  int offset = global.type.is_ref()
                   ? FixedArray::OffsetOfElementAt(global.index_in_buffer)
                   : ByteArray::OffsetOfElementAt(global.index_in_buffer);
  return buffer + offset;
}

wasm::WasmValue WasmTrustedInstanceData::GetGlobalValue(
    Isolate* isolate, const wasm::WasmGlobal& global) {
  DisallowGarbageCollection no_gc;
  Address storage = GetGlobalStorage(global, no_gc);
  if (global.type.is_ref()) {
    DirectHandle<Object> value{ObjectSlot{storage}.load(), isolate};
    return wasm::WasmValue(value, module()->canonical_type(global.type));
  }
  switch (global.type.kind()) {
#define CASE_TYPE(valuetype, ctype) \
  case wasm::valuetype:             \
    return wasm::WasmValue(base::ReadUnalignedValue<ctype>(storage));
    FOREACH_WASMVALUE_CTYPES(CASE_TYPE)
#undef CASE_TYPE
    default:
      UNREACHABLE();
  }
}

const wasm::CanonicalStructType* WasmStruct::GcSafeType(Tagged<Map> map) {
  return wasm::GetTypeCanonicalizer()->LookupStruct(
      GcSafeTypeInfo(map)->type_index());
}

// static
uint32_t WasmStruct::ComputeTaggedFieldMask(
    const wasm::CanonicalStructType* type, InstanceType instance_type) {
  uint32_t mask = 0;
  if (type->is_descriptor() && instance_type == WASM_STRUCT_TYPE) {
    DCHECK(!v8_flags.wasm_merged_descriptors);
    DCHECK(type->field_count() == 0 || type->field_offset(0) != 0);
    // The associated Map is stored where the first field would otherwise be.
    mask |= uint32_t{1};
  }
  for (uint32_t i = 0; i < type->field_count(); ++i) {
    if (!type->field(i).is_ref()) continue;
    uint32_t offset = type->field_offset(i);
    DCHECK_EQ(offset % kTaggedSize, 0);
    uint32_t slot = offset / kTaggedSize;
    if (slot >= WasmTypeInfo::kMaxFastStructTaggedSlots) {
      return WasmTypeInfo::kStructTaggedFieldMaskOverflow;
    }
    mask |= uint32_t{1} << slot;
  }
  return mask;
}

// TODO(jkummerow): To be replaced by WasmCustomMap::AllocateUninitialized.
// Allocates a Wasm Struct that is a descriptor for another type, leaving
// its fields uninitialized.
// Descriptor structs have a 1:1 relationship with the internal "RTT" (aka
// v8::internal::Map) of the struct type they are describing, so this RTT
// is allocated along with the descriptor below, and the links between them
// are set up. RTTs with custom descriptors always are subtypes of the
// canonical RTT for the same type, so that canonical RTT is installed as the
// super-RTT of the customized RTT.
// The RTT/map of the descriptor itself is provided by the caller as {map}.
//
// The eventual on-heap object structure will be something like the following,
// where (A) is the object returned by this function, and (B) is allocated
// along with it. There will likely be many instances of (C), and they will be
// allocated (much) later, by one or more {struct.new} instructions that
// take (A) as input and retrieve (B) from it.
// (D) is the {map} passed to this function.
//
//   Wasm struct (C):                    Wasm Descriptor Struct (A):
//   +-----------+                       +-----------+
//   | Map       |------\                | Map (D)   |
//   +-----------+      |                +-----------+
//   | hash      |      |                | hash      |
//   +-----------+      |       /--------| RTT       |
//   | fields... |      v  (B)  v        +-----------+
//   |           |   +-------------+     | fields... |
//   +-----------+   | Meta-map    |     |           |
//                   +-------------+     +-----------+
//                   | ...         |         ^
//                   | Descriptor  |---------/
//                   | ...         |
//                   +-------------+
// static
DirectHandle<WasmStruct> WasmStruct::AllocateDescriptorUninitialized(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
    wasm::ModuleTypeIndex index, DirectHandle<Map> map,
    DirectHandle<Object> first_field) {
  DCHECK(!v8_flags.wasm_merged_descriptors);
  const wasm::WasmModule* module = trusted_data->module();
  const wasm::TypeDefinition& type = module->type(index);
  DCHECK(type.is_descriptor());
  // TODO(jkummerow): Figure out support for shared objects.
  if (type.is_shared) UNIMPLEMENTED();
  wasm::CanonicalTypeIndex described_index =
      module->canonical_type_id(type.describes);
  DirectHandle<Map> rtt_parent{
      Cast<Map>(trusted_data->managed_object_maps()->get(type.describes.index)),
      isolate};
  DirectHandle<NativeContext> context(
      Cast<NativeContext>(trusted_data->native_context()), isolate);
  // There's always at least one supertype for {rtt_parent}.
  int num_supertypes = module->type(type.describes).subtyping_depth + 1;
  DirectHandle<Map> rtt = CreateStructMap(isolate, described_index, rtt_parent,
                                          num_supertypes, context);
  rtt->set_immediate_supertype_map(*rtt_parent);

  if (v8_flags.wasm_js_interop && !IsSmi(*first_field) &&
      IsJSReceiver(Cast<HeapObject>(*first_field))) {
    DirectHandle<JSPrototype> prototype =
        direct_handle(Cast<JSReceiver>(*first_field), isolate);
    Map::SetPrototype(isolate, rtt, prototype);
  }

  DirectHandle<WasmStruct> descriptor =
      isolate->factory()->NewWasmStructUninitialized(type.struct_type, map,
                                                     AllocationType::kOld);
  // The struct's body is uninitialized. As soon as we return, callers will
  // take care of that. Until then, no allocations are allowed.
  DisallowGarbageCollection no_gc;
  descriptor->set_described_rtt(*rtt);
  rtt->set_custom_descriptor(*descriptor);
  return descriptor;
}

// Allocates a Wasm Struct that is a descriptor for another type, leaving
// its fields uninitialized.
// Custom Descriptor structs are subtypes of Map, so they begin with all the
// inherited Map fields, and add their custom struct fields afterwards.
// RTTs with custom descriptors always are subtypes of the canonical RTT for
// the same type, so that canonical RTT is installed as the super-RTT.
// The RTT/map of the descriptor itself is provided by the caller as {map}.
//
// The eventual on-heap object structure will be something like the following,
// where (A) is the object returned by this function. There will likely be
// many instances of (C), and they will be allocated (much) later, by one or
// more {struct.new} instructions that take (A) as input.
// (D) is the {map} passed to this function.
// Notably, (D) encodes how big (A) is; its instance_size field stores the
// size directly when it fits (<= JSObject::kMaxInstanceSize), or
// {kVariableSizeSentinel} otherwise, and {EncodeInstanceSizeInMap} always
// stores the full 16-bit instance size.
//
//   Wasm struct (C):          Wasm Custom Map (A):
//   +-----------+             +------------+
//   | Map       |------------>| Map (D)    |
//   +-----------+             +------------+
//   | hash      |             | ...        |
//   +-----------+             | Map fields |
//   | fields... |             | ...        |
//   |           |             +------------+
//   +-----------+             | fields...  |
//                             |            |
//                             +------------+
// static
DirectHandle<WasmCustomMap> WasmCustomMap::AllocateUninitialized(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
    wasm::ModuleTypeIndex index, DirectHandle<Map> map,
    DirectHandle<Object> first_field) {
  DCHECK(v8_flags.wasm_merged_descriptors);
  const wasm::WasmModule* module = trusted_data->module();
  const wasm::TypeDefinition& type = module->type(index);
  DCHECK(type.is_descriptor());
  // TODO(jkummerow): Figure out support for shared objects.
  if (type.is_shared) UNIMPLEMENTED();
  wasm::CanonicalTypeIndex described_index =
      module->canonical_type_id(type.describes);
  DirectHandle<Map> rtt_parent{
      Cast<Map>(trusted_data->managed_object_maps()->get(type.describes.index)),
      isolate};
  DCHECK_EQ(trusted_data->native_context(), isolate->raw_native_context());
  // There's always at least one supertype for {rtt_parent}.
  const wasm::TypeDefinition& described_type = module->type(type.describes);
  int num_supertypes = described_type.subtyping_depth + 1;
  DirectHandle<JSPrototype> prototype;
  if (v8_flags.wasm_js_interop && !IsSmi(*first_field) &&
      IsJSReceiver(Cast<HeapObject>(*first_field))) {
    prototype = direct_handle(Cast<JSReceiver>(*first_field), isolate);
    // Optimize {prototype} as prototype, so that {Map::SetPrototype} below
    // won't allocate while trying to do that implicitly.
    if (IsJSObjectThatCanBeTrackedAsPrototype(*prototype)) {
      JSObject::OptimizeAsPrototype(Cast<JSObject>(prototype), true);
    }
  }
  int described_size = described_type.is_descriptor()
                           ? WasmCustomMap::Size(described_type.struct_type)
                           : WasmStruct::Size(described_type.struct_type);
  InstanceType described_instance_type =
      described_type.is_descriptor() ? WASM_CUSTOM_MAP_TYPE : WASM_STRUCT_TYPE;
  DirectHandle<WasmCustomMap> descriptor =
      isolate->factory()->NewWasmCustomMapUninitialized(
          type.struct_type, described_index, described_size,
          described_instance_type, rtt_parent, num_supertypes, map);
  DisallowGarbageCollection no_gc;
  DCHECK(!type.is_shared);
  // TODO(manoskouk): If the above check is violated (i.e. we have shared custom
  // descriptors), remove it and add a publish guard:
  // SharedObjectConditionalSafePublishGuard publish_guard(*descriptor,
  //                                                       type.is_shared);
  if (!prototype.is_null()) {
    Map::SetPrototype(isolate, descriptor, prototype);
  }
  return descriptor;
}

namespace {

wasm::WasmValue GetFieldValueImpl(HeapObject* obj, uint32_t index,
                                  int header_size) {
  const wasm::CanonicalStructType* type =
      wasm::GetTypeCanonicalizer()->LookupStruct(
          obj->map()->wasm_type_info()->type_index());
  wasm::CanonicalValueType field_type = type->field(index);
  int field_offset = header_size + type->field_offset(index);
  Address field_address = obj->GetFieldAddress(field_offset);
  switch (field_type.kind()) {
#define CASE_TYPE(valuetype, ctype) \
  case wasm::valuetype:             \
    return wasm::WasmValue(base::ReadUnalignedValue<ctype>(field_address));
    CASE_TYPE(kI8, int8_t)
    CASE_TYPE(kI16, int16_t)
    FOREACH_WASMVALUE_CTYPES(CASE_TYPE)
#undef CASE_TYPE
    case wasm::kF16:
      return wasm::WasmValue(fp16_ieee_to_fp32_value(
          base::ReadUnalignedValue<uint16_t>(field_address)));
    case wasm::kRef:
    case wasm::kRefNull: {
      DirectHandle<Object> ref(TaggedField<Object>::load(obj, field_offset),
                               Isolate::Current());
      return wasm::WasmValue(ref, field_type);
    }
    case wasm::kVoid:
    case wasm::kTop:
    case wasm::kBottom:
      UNREACHABLE();
  }
  UNREACHABLE();
}

}  // namespace

// Atomic accesses to fields in descriptors require 8-byte alignment.
static_assert(WasmCustomMap::kHeaderSize % 8 == 0);

wasm::WasmValue WasmStruct::GetFieldValue(uint32_t index) {
  return GetFieldValueImpl(this, index, WasmStruct::kHeaderSize);
}

wasm::WasmValue WasmCustomMap::GetFieldValue(uint32_t index) {
  return GetFieldValueImpl(this, index, WasmCustomMap::kHeaderSize);
}

DirectHandle<WasmCustomMapWrapper> WasmCustomMap::CreateJSWrapper(
    Isolate* isolate, DirectHandle<WasmCustomMap> wasm_custom_map) {
  DCHECK(IsNull(wasm_custom_map->js_wrapper()));
  SharedFlag shared = wasm_custom_map->wasm_type_info()->type().is_shared();
  // Create a fresh map because WasmCustomMaps are conceptually tied to
  // prototypes and shouldn't share their maps.
  AllocationType map_allocation =
      shared ? AllocationType::kSharedMap : AllocationType::kMap;
  AllocationType obj_allocation =
      shared ? AllocationType::kSharedOld : AllocationType::kOld;
  DirectHandle<Map> meta_map(
      wasm_custom_map->native_context_for_wrapper()->meta_map(), isolate);
  constexpr int kNumProperties = 0;
  constexpr int kInstanceSize = WasmCustomMapWrapper::kHeaderSize;
  DirectHandle<Map> map = isolate->factory()->NewMapWithMetaMap(
      meta_map, WASM_CUSTOM_MAP_WRAPPER_TYPE, kInstanceSize,
      TERMINAL_FAST_ELEMENTS_KIND, kNumProperties, map_allocation);
  DirectHandle<WasmCustomMapWrapper> wrapper =
      Cast<WasmCustomMapWrapper>(isolate->factory()->NewJSObjectFromMap(
          map, obj_allocation, DirectHandle<AllocationSite>::null(),
          NewJSObjectType::kNoEmbedderFieldsAndNoApiWrapper));
  wrapper->set_wrapped(*wasm_custom_map);
  Tagged<JSPrototype> maybe_prototype = wasm_custom_map->map()->prototype();
  if (!IsNull(maybe_prototype)) {
    wrapper->map()->set_prototype(maybe_prototype);
  }
  wrapper->map()->set_is_extensible(false);
  wasm_custom_map->set_js_wrapper(*wrapper);
  return wrapper;
}

wasm::WasmValue WasmArray::GetElement(uint32_t index) {
  wasm::CanonicalValueType element_type =
      map()->wasm_type_info()->element_type();
  int element_offset = this->element_offset(index);
  Address element_address = this->field_address(element_offset);
  switch (element_type.kind()) {
#define CASE_TYPE(value_type, ctype) \
  case wasm::value_type:             \
    return wasm::WasmValue(base::ReadUnalignedValue<ctype>(element_address));
    CASE_TYPE(kI8, int8_t)
    CASE_TYPE(kI16, int16_t)
    FOREACH_WASMVALUE_CTYPES(CASE_TYPE)
#undef CASE_TYPE
    case wasm::kF16:
      return wasm::WasmValue(fp16_ieee_to_fp32_value(
          base::ReadUnalignedValue<uint16_t>(element_address)));
    case wasm::kRef:
    case wasm::kRefNull: {
      DirectHandle<Object> ref(TaggedField<Object>::load(this, element_offset),
                               Isolate::Current());
      return wasm::WasmValue(ref, element_type);
    }
    case wasm::kVoid:
    case wasm::kTop:
    case wasm::kBottom:
      UNREACHABLE();
  }
  UNREACHABLE();
}

void WasmArray::SetTaggedElement(uint32_t index, DirectHandle<Object> value,
                                 WriteBarrierMode mode) {
  DCHECK(map()->wasm_type_info()->element_type().is_ref());
  TaggedField<Object>::store(Tagged<WasmArray>(this), element_offset(index),
                             *value);
  CONDITIONAL_WRITE_BARRIER(Tagged<HeapObject>(this), element_offset(index),
                            *value, mode);
}

// static
DirectHandle<WasmTagObject> WasmTagObject::New(
    Isolate* isolate, const wasm::FunctionSig* sig,
    wasm::CanonicalTypeIndex type_index, DirectHandle<HeapObject> tag,
    DirectHandle<WasmTrustedInstanceData> trusted_data,
    MaybeDirectHandle<Map> maybe_map) {
  DirectHandle<JSFunction> tag_cons(
      isolate->native_context()->wasm_tag_constructor(), isolate);
  DirectHandle<JSObject> tag_object =
      NewWasmJSObject(isolate, maybe_map, tag_cons, AllocationType::kOld);
  DirectHandle<WasmTagObject> tag_wrapper = Cast<WasmTagObject>(tag_object);
  tag_wrapper->set_canonical_type_index(type_index.index);
  tag_wrapper->set_tag(*tag);
  if (!trusted_data.is_null()) {
    tag_wrapper->set_trusted_data(*trusted_data);
  } else {
    tag_wrapper->clear_trusted_data();
  }

  return tag_wrapper;
}

bool WasmTagObject::MatchesSignature(wasm::CanonicalTypeIndex expected_index) {
  return wasm::CanonicalTypeIndex{static_cast<uint32_t>(
             this->canonical_type_index())} == expected_index;
}

const wasm::CanonicalSig* WasmCapiFunction::sig() const {
  return shared()->wasm_capi_function_data()->internal()->sig();
}

#ifdef DEBUG
WasmCodePointer WasmDispatchTableData::WrapperCodePointerForDebugging(
    int index) {
  auto it = wrappers_.find(index);
  CHECK_NE(it, wrappers_.end());
  return it->second->code_pointer();
}
#endif

std::optional<std::shared_ptr<wasm::WasmWrapperHandle>>
WasmDispatchTableData::MaybeGetWrapperHandle(int index) const {
  auto it = wrappers_.find(index);
  if (it == wrappers_.end()) {
    return std::nullopt;
  }
  return it->second;
}

void WasmDispatchTableData::Add(
    int index, std::shared_ptr<wasm::WasmWrapperHandle> wrapper_handle) {
  auto [wrapper_cache, was_inserted] =
      wrappers_.emplace(index, std::move(wrapper_handle));
  USE(was_inserted);
  DCHECK(was_inserted);
}

void WasmDispatchTableData::Remove(int index) { wrappers_.erase(index); }

namespace {
template <typename T>
concept AnyWasmDispatchTable = std::same_as<WasmDispatchTable, T> ||
                               std::same_as<WasmDispatchTableForImports, T>;

template <AnyWasmDispatchTable DispatchTable>
void SetForNonWrapper(Tagged<DispatchTable> dispatch_table, int index,
                      Tagged<WasmTrustedInstanceData> implicit_arg,
                      WasmCodePointer call_target,
                      wasm::CanonicalTypeIndex sig_id,
#if V8_ENABLE_DRUMBRAKE
                      uint32_t function_index,
#endif  // V8_ENABLE_DRUMBRAKE
                      WasmDispatchTable::NewOrExistingEntry new_or_existing) {
  SBXCHECK_BOUNDS(index, dispatch_table->length());
  DCHECK(IsWasmTrustedInstanceData(implicit_arg));
  const int offset = dispatch_table->OffsetOf(index);
  if (!v8_flags.wasm_jitless) {
    // When overwriting an existing entry, we must decrement the refcount
    // of any overwritten wrappers. When initializing an entry, we must not
    // read uninitialized memory.
    if (new_or_existing == WasmDispatchTable::kExistingEntry) {
      dispatch_table->offheap_data()->Remove(index);
    }
    dispatch_table->template WriteField<uint32_t>(
        offset + DispatchTable::kTargetBias, call_target.value());
  } else {
#if V8_ENABLE_DRUMBRAKE
    // Ignore call_target, not used in jitless mode.
    dispatch_table->template WriteField<int>(
        offset + DispatchTable::kFunctionIndexBias, function_index);
#endif  // V8_ENABLE_DRUMBRAKE
  }
  dispatch_table->WriteProtectedPointerField(
      offset + DispatchTable::kImplicitArgBias,
      TrustedCast<TrustedObject>(implicit_arg));
  CONDITIONAL_WRITE_BARRIER(dispatch_table,
                            offset + DispatchTable::kImplicitArgBias,
                            implicit_arg, UPDATE_WRITE_BARRIER);
  // WasmDispatchTableForImports does not store signatures (no kSigBias).
  if constexpr (requires { DispatchTable::kSigBias; }) {
    DCHECK(sig_id.valid());
    dispatch_table->template WriteField<uint32_t>(
        offset + DispatchTable::kSigBias, sig_id.index);
  } else {
    DCHECK(!sig_id.valid());
  }
}
}  // namespace

void WasmDispatchTable::SetForNonWrapper(
    int index, Tagged<WasmTrustedInstanceData> implicit_arg,
    WasmCodePointer call_target, wasm::CanonicalTypeIndex sig_id,
#if V8_ENABLE_DRUMBRAKE
    uint32_t function_index,
#endif  // V8_ENABLE_DRUMBRAKE
    WasmDispatchTable::NewOrExistingEntry new_or_existing) {
  return ::v8::internal::SetForNonWrapper<WasmDispatchTable>(
      this, index, implicit_arg, call_target, sig_id,
#if V8_ENABLE_DRUMBRAKE
      function_index,
#endif
      new_or_existing);
}

void WasmDispatchTableForImports::SetForNonWrapper(
    int index, Tagged<WasmTrustedInstanceData> implicit_arg,
    WasmCodePointer call_target,
#if V8_ENABLE_DRUMBRAKE
    uint32_t function_index,
#endif  // V8_ENABLE_DRUMBRAKE
    WasmDispatchTable::NewOrExistingEntry new_or_existing) {
  return ::v8::internal::SetForNonWrapper<WasmDispatchTableForImports>(
      this, index, implicit_arg, call_target,
      wasm::CanonicalTypeIndex::Invalid(),
#if V8_ENABLE_DRUMBRAKE
      function_index,
#endif
      new_or_existing);
}

namespace {
template <AnyWasmDispatchTable DispatchTable>
void SetForWrapper(Tagged<DispatchTable> dispatch_table, int index,
                   Tagged<WasmImportData> implicit_arg,
                   std::shared_ptr<wasm::WasmWrapperHandle> wrapper_handle,
                   wasm::CanonicalTypeIndex sig_id,
#if V8_ENABLE_DRUMBRAKE
                   uint32_t function_index,
#endif  // V8_ENABLE_DRUMBRAKE
                   WasmDispatchTable::NewOrExistingEntry new_or_existing) {
  DCHECK_NE(implicit_arg, Smi::zero());
  SBXCHECK(v8_flags.wasm_jitless || !wrapper_handle->has_code() ||
           !wrapper_handle->code()->is_dying());
  SBXCHECK_BOUNDS(index, dispatch_table->length());
  const int offset = dispatch_table->OffsetOf(index);
  dispatch_table->WriteProtectedPointerField(
      offset + DispatchTable::kImplicitArgBias,
      TrustedCast<TrustedObject>(implicit_arg));
  CONDITIONAL_WRITE_BARRIER(dispatch_table,
                            offset + DispatchTable::kImplicitArgBias,
                            implicit_arg, UPDATE_WRITE_BARRIER);
  if (!v8_flags.wasm_jitless) {
    // When overwriting an existing entry, we must decrement the refcount
    // of any overwritten wrappers. When initializing an entry, we must not
    // read uninitialized memory.
    if (new_or_existing == WasmDispatchTable::kExistingEntry) {
      dispatch_table->offheap_data()->Remove(index);
    }
    dispatch_table->template WriteField<uint32_t>(
        offset + DispatchTable::kTargetBias,
        wrapper_handle->code_pointer().value());
    dispatch_table->offheap_data()->Add(index, std::move(wrapper_handle));
  } else {
#if V8_ENABLE_DRUMBRAKE
    // Ignore call_target, not used in jitless mode.
    dispatch_table->template WriteField<int>(
        offset + DispatchTable::kFunctionIndexBias, function_index);
#endif  // V8_ENABLE_DRUMBRAKE
  }
  // WasmDispatchTableForImports does not store signatures (no kSigBias).
  if constexpr (requires { DispatchTable::kSigBias; }) {
    DCHECK(sig_id.valid());
    dispatch_table->template WriteField<uint32_t>(
        offset + DispatchTable::kSigBias, sig_id.index);
  } else {
    DCHECK(!sig_id.valid());
  }
}
}  // namespace

void WasmDispatchTable::SetForWrapper(
    int index, Tagged<WasmImportData> implicit_arg,
    std::shared_ptr<wasm::WasmWrapperHandle> wrapper_handle,
    wasm::CanonicalTypeIndex sig_id,
#if V8_ENABLE_DRUMBRAKE
    uint32_t function_index,
#endif  // V8_ENABLE_DRUMBRAKE
    WasmDispatchTable::NewOrExistingEntry new_or_existing) {
  return ::v8::internal::SetForWrapper<WasmDispatchTable>(
      this, index, implicit_arg, wrapper_handle, sig_id,
#if V8_ENABLE_DRUMBRAKE
      function_index,
#endif  // V8_ENABLE_DRUMBRAKE
      new_or_existing);
}

void WasmDispatchTableForImports::SetForWrapper(
    int index, Tagged<WasmImportData> implicit_arg,
    std::shared_ptr<wasm::WasmWrapperHandle> wrapper_handle,
#if V8_ENABLE_DRUMBRAKE
    uint32_t function_index,
#endif  // V8_ENABLE_DRUMBRAKE
    WasmDispatchTable::NewOrExistingEntry new_or_existing) {
  return ::v8::internal::SetForWrapper<WasmDispatchTableForImports>(
      this, index, implicit_arg, std::move(wrapper_handle),
      wasm::CanonicalTypeIndex::Invalid(),
#if V8_ENABLE_DRUMBRAKE
      function_index,
#endif  // V8_ENABLE_DRUMBRAKE
      new_or_existing);
}

namespace {
template <AnyWasmDispatchTable DispatchTable>
void DispatchTableClear(Tagged<DispatchTable> dispatch_table, int index,
                        WasmDispatchTable::NewOrExistingEntry new_or_existing) {
  SBXCHECK_BOUNDS(index, dispatch_table->length());
  const int offset = dispatch_table->OffsetOf(index);
  // When clearing an existing entry, we must update the refcount of any
  // wrappers. When clear-initializing new entries, we must not read
  // uninitialized memory.
  if (new_or_existing == WasmDispatchTable::kExistingEntry) {
    dispatch_table->offheap_data()->Remove(index);
  }
  dispatch_table->ClearProtectedPointerField(offset +
                                             DispatchTable::kImplicitArgBias);
  dispatch_table->template WriteField<uint32_t>(
      offset + DispatchTable::kTargetBias,
      wasm::kInvalidWasmCodePointer.value());
  // WasmDispatchTableForImports does not store signatures (no kSigBias).
  if constexpr (requires { DispatchTable::kSigBias; }) {
    dispatch_table->template WriteField<int>(offset + DispatchTable::kSigBias,
                                             -1);
  }
}
}  // namespace

void WasmDispatchTable::Clear(
    int index, WasmDispatchTable::NewOrExistingEntry new_or_existing) {
  if (new_or_existing == WasmDispatchTable::kExistingEntry) {
    SBXCHECK(table_type().is_nullable());
  }
  DispatchTableClear<WasmDispatchTable>(this, index, new_or_existing);
#if V8_ENABLE_DRUMBRAKE
  if (v8_flags.wasm_jitless &&
      new_or_existing == WasmDispatchTable::kExistingEntry) {
    // SANDBOX SAFETY: `ClearIndirectCallCacheEntry` ->
    // `GetOrCreateInterpreter*` can allocate and trigger GC.
    // `protected_uses` is a `ProtectedWeakFixedArray` in trusted space, which
    // is an evacuation candidate during mark-compact. Without
    // conservative stack scanning, a raw `Tagged<>` on the C++ stack is not a
    // known GC root, so it would become a stale pointer if the array is moved.
    // Wrap `uses` in a `DirectHandle` so its slot is tracked through GC.
    Isolate* isolate = Isolate::Current();
    DirectHandle<ProtectedWeakFixedArray> uses(protected_uses(), isolate);
    int used_length = GetUsedLength(*uses);
    for (int i = kReservedSlotOffset; i < used_length; i += 2) {
      if (uses->get(i).IsCleared()) continue;
      Tagged<WasmTrustedInstanceData> trusted_instance_data =
          GetInstance(*uses, i);
      if (trusted_instance_data->has_interpreter_handle()) {
        int table_index = GetTableIndex(*uses, i);
        wasm::WasmInterpreterRuntime::ClearIndirectCallCacheEntry(
            isolate, direct_handle(trusted_instance_data, isolate), table_index,
            index);
      }
    }
  }
#endif  // V8_ENABLE_DRUMBRAKE
}
void WasmDispatchTableForImports::Clear(
    int index, WasmDispatchTable::NewOrExistingEntry new_or_existing) {
  DispatchTableClear<WasmDispatchTableForImports>(this, index, new_or_existing);
}

std::optional<std::shared_ptr<wasm::WasmWrapperHandle>>
WasmDispatchTableForImports::MaybeGetWrapperHandle(int index) {
  return offheap_data()->MaybeGetWrapperHandle(index);
}

// static
void WasmDispatchTable::AddUse(Isolate* isolate,
                               DirectHandle<WasmDispatchTable> dispatch_table,
                               DirectHandle<WasmTrustedInstanceData> instance,
                               int table_index) {
  Tagged<ProtectedWeakFixedArray> uses =
      MaybeGrowUsesList(isolate, dispatch_table);
  int cursor = GetUsedLength(uses);
  // {MaybeGrowUsesList} ensures that we have enough capacity.
  SetEntry(uses, cursor, *instance, table_index);
  SetUsedLength(uses, cursor + 2);
}

// static
Tagged<ProtectedWeakFixedArray> WasmDispatchTable::MaybeGrowUsesList(
    Isolate* isolate, DirectHandle<WasmDispatchTable> dispatch_table) {
  Tagged<ProtectedWeakFixedArray> uses = dispatch_table->protected_uses();
  const uint32_t capacity = uses->length().value();
  if (capacity == 0) {
    constexpr uint32_t kInitialLength = 3;  // 1 slot + 1 pair.
    DirectHandle<ProtectedWeakFixedArray> new_uses =
        isolate->factory()->NewProtectedWeakFixedArray(kInitialLength);
    SetUsedLength(*new_uses, kReservedSlotOffset);
    dispatch_table->set_protected_uses(*new_uses);
    return *new_uses;
  }
  int int_used_length = GetUsedLength(uses);
  DCHECK_GE(int_used_length, 0);
  uint32_t used_length = static_cast<uint32_t>(int_used_length);
  if (used_length < capacity) return uses;
  // Try to compact, grow if that doesn't free up enough space.
  uint32_t cleared_entries = 0;
  uint32_t write_cursor = kReservedSlotOffset;
  for (uint32_t i = kReservedSlotOffset; i < capacity; i += 2) {
    DCHECK(uses->get(i).IsWeakOrCleared());
    if (uses->get(i).IsCleared()) {
      cleared_entries++;
      continue;
    }
    if (write_cursor != i) {
      CopyEntry(uses, write_cursor, uses, i);
    }
    write_cursor += 2;
  }
  // We need at least one free entry. We want at least half the array to be
  // empty; each entry needs two slots.
  uint32_t min_free_entries = 1 + (capacity >> 2);
  if (cleared_entries >= min_free_entries) {
    SetUsedLength(uses, write_cursor);
    return uses;
  }
  // Grow by 50%, at least one entry.
  DirectHandle<ProtectedWeakFixedArray> uses_handle(uses, isolate);
  uses = {};
  uint32_t old_entries = capacity >> 1;  // Two slots per entry.
  uint32_t new_entries =
      std::max(old_entries + 1, old_entries + (old_entries >> 1));
  uint32_t new_capacity = new_entries * 2 + kReservedSlotOffset;
  DirectHandle<ProtectedWeakFixedArray> new_uses =
      isolate->factory()->NewProtectedWeakFixedArray(new_capacity);
  // The allocation could have triggered GC, freeing more entries.
  // The previous compaction's {write_cursor} is the new upper bound on
  // existing entries.
  used_length = write_cursor;
  DisallowGarbageCollection no_gc;
  uses = *uses_handle;
  write_cursor = kReservedSlotOffset;
  for (uint32_t i = kReservedSlotOffset; i < used_length; i += 2) {
    if (uses->get(i).IsCleared()) continue;
    CopyEntry(*new_uses, write_cursor, uses, i);
    write_cursor += 2;
  }
  SetUsedLength(*new_uses, write_cursor);
  dispatch_table->set_protected_uses(*new_uses);
  return *new_uses;
}

// static
DirectHandle<WasmDispatchTable> WasmDispatchTable::Grow(
    Isolate* isolate, DirectHandle<WasmDispatchTable> old_table,
    uint32_t new_length) {
  uint32_t old_length = old_table->length();
  // This method should only be called if we actually grow. For sandbox
  // purposes we also want to ensure tables can never shrink below their
  // static minimum size.
  SBXCHECK_LT(old_length, new_length);
  // We should never try to grow the empty dispatch table; it has a too generic
  // type.
  SBXCHECK(!old_table.is_identical_to(
      isolate->factory()->empty_wasm_dispatch_table()));

  uint32_t old_capacity = old_table->capacity();
  // Catch possible corruption. {new_length} is computed from untrusted data.
  SBXCHECK_LE(new_length, wasm::max_table_size());
  // {old_length} and {old_capacity} are read from trusted space, so we trust
  // them. The DCHECKs give fuzzers a chance to catch potential bugs.
  DCHECK_LE(old_length, wasm::max_table_size());
  DCHECK_LE(old_capacity, wasm::max_table_size());

  if (new_length < old_capacity) {
    RELEASE_WRITE_INT32_FIELD(old_table, kLengthOffset, new_length);
    // All fields within the old capacity are already cleared (see below).
    return old_table;
  }

  // Grow table exponentially to guarantee amortized constant allocation and gc
  // time.
  uint32_t limit =
      std::min<uint32_t>(WasmDispatchTable::kMaxLength, wasm::max_table_size());
  uint32_t max_grow = limit - old_capacity;
  uint32_t min_grow = new_length - old_capacity;
  CHECK_LE(min_grow, max_grow);
  // Grow by old capacity, and at least by 8. Clamp to min_grow and max_grow.
  uint32_t exponential_grow = std::max(old_capacity, 8u);
  uint32_t grow = std::clamp(exponential_grow, min_grow, max_grow);
  uint32_t new_capacity = old_capacity + grow;
  DCHECK_LE(new_capacity, limit);
  DirectHandle<WasmDispatchTable> new_table =
      isolate->factory()->NewWasmDispatchTable(new_capacity,
                                               old_table->table_type());

  DisallowGarbageCollection no_gc;
  // Writing non-atomically is fine here because this is a freshly allocated
  // object.
  new_table->WriteField<int>(kLengthOffset, new_length);
  for (uint32_t i = 0; i < old_length; ++i) {
    WasmCodePointer call_target = old_table->target(i);
    Tagged<Object> implicit_arg = old_table->implicit_arg(i);

    if (implicit_arg == Smi::zero()) {
      DispatchTableClear(*new_table, i, kNewEntry);
      continue;
    }

    const int offset = OffsetOf(i);
    if (!v8_flags.wasm_jitless) {
      new_table->WriteField<uint32_t>(offset + kTargetBias,
                                      call_target.value());
    } else {
#if V8_ENABLE_DRUMBRAKE
      // Ignore call_target, not used in jitless mode.
      new_table->WriteField<int>(offset + kFunctionIndexBias,
                                 old_table->function_index(i));
#endif  // V8_ENABLE_DRUMBRAKE
    }
    new_table->WriteProtectedPointerField(
        offset + kImplicitArgBias, TrustedCast<TrustedObject>(implicit_arg));
    CONDITIONAL_WRITE_BARRIER(*new_table, offset + kImplicitArgBias,
                              implicit_arg, UPDATE_WRITE_BARRIER);
    new_table->WriteField<uint32_t>(offset + kSigBias, old_table->sig(i).index);
  }

  if (old_table->has_protected_offheap_data()) {
    new_table->offheap_data()->wrappers_ =
        std::move(old_table->offheap_data()->wrappers_);
  }

  // Update users.
  Tagged<ProtectedWeakFixedArray> uses = old_table->protected_uses();
  new_table->set_protected_uses(uses);
  int used_length = GetUsedLength(uses);
  for (int i = kReservedSlotOffset; i < used_length; i += 2) {
    if (uses->get(i).IsCleared()) continue;
    Tagged<WasmTrustedInstanceData> instance = GetInstance(uses, i);
    int table_index = GetTableIndex(uses, i);
    DCHECK_EQ(instance->dispatch_tables()->get(table_index), *old_table);
    instance->dispatch_tables()->set(table_index, *new_table);
    if (table_index == 0) {
      DCHECK_EQ(instance->dispatch_table0(), *old_table);
      instance->set_dispatch_table0(*new_table);
    }
  }

  // Make the old table inaccessible to avoid dangling uses via in-sandbox
  // corruption.
  old_table->Unpublish(isolate);
  // As an additional layer of defense against stale pointers from other
  // trusted objects, we also clear the old table.
  old_table->set_protected_uses(
      *isolate->factory()->empty_protected_weak_fixed_array());
  for (uint32_t i = 0; i < old_length; ++i) {
    // Note: We pass `kNewEntry` here since the offheap data was already moved
    // to the new table and we do not want to update anything there.
    DispatchTableClear(*old_table, i, WasmDispatchTable::kNewEntry);
  }

  return new_table;
}

bool WasmCapiFunction::MatchesSignature(
    wasm::CanonicalTypeIndex other_canonical_sig_index) const {
  const wasm::CanonicalSig* sig =
      shared()->wasm_capi_function_data()->internal()->sig();
#if DEBUG
  // TODO(14034): Change this if indexed types are allowed.
  for (wasm::CanonicalValueType type : sig->all()) {
    CHECK(!type.has_index());
  }
#endif
  // TODO(14034): Check for subtyping instead if C API functions can define
  // signature supertype.
  return sig->index() == other_canonical_sig_index;
}

// static
DirectHandle<WasmExceptionPackage> WasmExceptionPackage::New(
    Isolate* isolate, DirectHandle<WasmExceptionTag> exception_tag, int size,
    MaybeDirectHandle<Map> maybe_map) {
  DirectHandle<FixedArray> values = isolate->factory()->NewFixedArray(size);
  return New(isolate, exception_tag, values, maybe_map);
}

DirectHandle<WasmExceptionPackage> WasmExceptionPackage::New(
    Isolate* isolate, DirectHandle<WasmExceptionTag> exception_tag,
    DirectHandle<FixedArray> values, MaybeDirectHandle<Map> maybe_map) {
  DirectHandle<JSFunction> exception_cons(
      isolate->native_context()->wasm_exception_constructor(), isolate);
  DirectHandle<JSObject> exception =
      NewWasmJSObject(isolate, maybe_map, exception_cons);
  exception->InObjectPropertyPutAtIndex(kTagIndex, *exception_tag);
  exception->InObjectPropertyPutAtIndex(kValuesIndex, *values);
  return Cast<WasmExceptionPackage>(exception);
}

// static
DirectHandle<Object> WasmExceptionPackage::GetExceptionTag(
    Isolate* isolate, DirectHandle<WasmExceptionPackage> exception_package) {
  DirectHandle<Object> tag;
  if (JSReceiver::GetProperty(isolate, exception_package,
                              isolate->factory()->wasm_exception_tag_symbol())
          .ToHandle(&tag)) {
    return tag;
  }
  return isolate->factory()->undefined_value();
}

// static
DirectHandle<Object> WasmExceptionPackage::GetExceptionValues(
    Isolate* isolate, DirectHandle<WasmExceptionPackage> exception_package) {
  DirectHandle<Object> values;
  if (JSReceiver::GetProperty(
          isolate, exception_package,
          isolate->factory()->wasm_exception_values_symbol())
          .ToHandle(&values)) {
    DCHECK_IMPLIES(!IsUndefined(*values), IsFixedArray(*values));
    return values;
  }
  return isolate->factory()->undefined_value();
}

void EncodeI32ExceptionValue(DirectHandle<FixedArray> encoded_values,
                             uint32_t* encoded_index, uint32_t value) {
  encoded_values->set((*encoded_index)++, Smi::FromInt(value >> 16));
  encoded_values->set((*encoded_index)++, Smi::FromInt(value & 0xffff));
}

void EncodeI64ExceptionValue(DirectHandle<FixedArray> encoded_values,
                             uint32_t* encoded_index, uint64_t value) {
  EncodeI32ExceptionValue(encoded_values, encoded_index,
                          static_cast<uint32_t>(value >> 32));
  EncodeI32ExceptionValue(encoded_values, encoded_index,
                          static_cast<uint32_t>(value));
}

void DecodeI32ExceptionValue(DirectHandle<FixedArray> encoded_values,
                             uint32_t* encoded_index, uint32_t* value) {
  uint32_t msb = Cast<Smi>(encoded_values->get((*encoded_index)++)).value();
  uint32_t lsb = Cast<Smi>(encoded_values->get((*encoded_index)++)).value();
  *value = (msb << 16) | (lsb & 0xffff);
}

void DecodeI64ExceptionValue(DirectHandle<FixedArray> encoded_values,
                             uint32_t* encoded_index, uint64_t* value) {
  uint32_t lsb = 0, msb = 0;
  DecodeI32ExceptionValue(encoded_values, encoded_index, &msb);
  DecodeI32ExceptionValue(encoded_values, encoded_index, &lsb);
  *value = (static_cast<uint64_t>(msb) << 32) | static_cast<uint64_t>(lsb);
}

bool UseGenericWasmToJSWrapper(wasm::ImportCallKind kind,
                               const wasm::CanonicalSig* sig,
                               wasm::Suspend suspend) {
  if (!wasm::IsJSFunctionKind(kind)) {
    return false;
  }
  DCHECK(wasm::IsJSCompatibleSignature(sig));
#if !V8_TARGET_ARCH_X64 && !V8_TARGET_ARCH_ARM64 && !V8_TARGET_ARCH_ARM && \
    !V8_TARGET_ARCH_IA32 && !V8_TARGET_ARCH_RISCV64 &&                     \
    !V8_TARGET_ARCH_RISCV32 && !V8_TARGET_ARCH_PPC64 &&                    \
    !V8_TARGET_ARCH_S390X && !V8_TARGET_ARCH_LOONG64 && !V8_TARGET_ARCH_MIPS64
  return false;
#else
  if (suspend != wasm::Suspend::kNoSuspend) return false;

  return v8_flags.wasm_generic_wrapper;
#endif
}

#ifdef DEBUG

namespace {

constexpr uint32_t kBytesPerExceptionValuesArrayElement = 2;

size_t ComputeEncodedElementSize(wasm::CanonicalValueType type) {
  size_t byte_size = type.value_kind_size();
  DCHECK_EQ(byte_size % kBytesPerExceptionValuesArrayElement, 0);
  DCHECK_LE(1, byte_size / kBytesPerExceptionValuesArrayElement);
  return byte_size / kBytesPerExceptionValuesArrayElement;
}

}  // namespace

#endif  // DEBUG

// static
uint32_t WasmExceptionPackage::GetEncodedSize(const WasmModule* module,
                                              const wasm::WasmTag* tag) {
  wasm::CanonicalTypeIndex index = module->canonical_sig_id(tag->sig_index);
  const wasm::CanonicalSig* csig =
      wasm::GetTypeCanonicalizer()->LookupFunctionSignature(index);
  return GetEncodedSize(csig);
}

// static
uint32_t WasmExceptionPackage::GetEncodedSize(const wasm::CanonicalSig* sig) {
  uint32_t encoded_size = 0;
  for (size_t i = 0; i < sig->parameter_count(); ++i) {
    switch (sig->GetParam(i).kind()) {
      case wasm::kI32:
      case wasm::kF32:
        DCHECK_EQ(2, ComputeEncodedElementSize(sig->GetParam(i)));
        encoded_size += 2;
        break;
      case wasm::kI64:
      case wasm::kF64:
        DCHECK_EQ(4, ComputeEncodedElementSize(sig->GetParam(i)));
        encoded_size += 4;
        break;
      case wasm::kS128:
        DCHECK_EQ(8, ComputeEncodedElementSize(sig->GetParam(i)));
        encoded_size += 8;
        break;
      case wasm::kRef:
      case wasm::kRefNull:
        encoded_size += 1;
        break;
      case wasm::kVoid:
      case wasm::kTop:
      case wasm::kBottom:
      case wasm::kI8:
      case wasm::kI16:
      case wasm::kF16:
        UNREACHABLE();
    }
  }
  return encoded_size;
}

bool WasmExportedFunction::IsWasmExportedFunction(Tagged<Object> object) {
  if (!IsJSFunction(object)) return false;
  Tagged<JSFunction> js_function = Cast<JSFunction>(object);
  IsolateForSandbox isolate = GetCurrentIsolateForSandbox();
  Tagged<Code> code = js_function->code(isolate);
  if (CodeKind::JS_TO_WASM_FUNCTION != code->kind() &&
#if V8_ENABLE_DRUMBRAKE
      code->builtin_id() != Builtin::kJSToWasmInterpreterWrapper &&
#endif  // V8_ENABLE_DRUMBRAKE
      code->builtin_id() != Builtin::kJSToWasmWrapper &&
      code->builtin_id() != Builtin::kWasmStressSwitch) {
    return false;
  }
  Tagged<WasmExportedFunctionData> function_data;
  bool has_function_data =
      TryCast(js_function->shared()->GetTrustedData(isolate), &function_data);
  SBXCHECK(has_function_data);
  return !function_data->is_promising();
}

bool WasmCapiFunction::IsWasmCapiFunction(Tagged<Object> object) {
  if (!IsJSFunction(object)) return false;
  Tagged<JSFunction> js_function = Cast<JSFunction>(object);
  // TODO(jkummerow): Enable this when there is a JavaScript wrapper
  // able to call this function.
  // if (js_function->code()->kind() != CodeKind::WASM_TO_CAPI_FUNCTION) {
  //   return false;
  // }
  // DCHECK(js_function->shared()->HasWasmCapiFunctionData(
  //        GetCurrentIsolateForSandbox()));
  // return true;
  return js_function->shared()->HasWasmCapiFunctionData(
      GetCurrentIsolateForSandbox());
}

DirectHandle<WasmCapiFunction> WasmCapiFunction::New(
    Isolate* isolate, Address callback,
    DirectHandle<CppGCManagedBase> embedder_data,
    const wasm::CanonicalSig* sig) {
  // TODO(jkummerow): Install a JavaScript wrapper. For now, calling
  // these functions directly is unsupported; they can only be called
  // from Wasm code.

  // To support simulator builds, we potentially have to redirect the
  // callback (which is an address pointing into the C++ binary).
  callback = ExternalReference::Create(callback).address();

  DCHECK(wasm::GetTypeCanonicalizer()->Contains(sig));
  wasm::CanonicalTypeIndex sig_index = sig->index();
  DCHECK(!wasm::GetTypeCanonicalizer()->IsShared(sig_index));
  DCHECK_EQ(0, wasm::GetTypeCanonicalizer()->GetSubtypingDepth_Slow(sig_index));

  wasm::TypeCanonicalizer::PrepareForCanonicalTypeId(isolate, sig_index,
                                                     SharedFlag{false});
  Tagged<MaybeObject> maybe_canonical_map =
      isolate->heap()->wasm_canonical_rtts()->get(sig_index.index);
  DirectHandle<Map> rtt;
  if (!maybe_canonical_map.IsCleared()) {
    rtt = direct_handle(
        Cast<Map>(maybe_canonical_map.GetHeapObjectAssumeWeak()), isolate);
  } else {
    rtt = CreateFuncRefMap(isolate, sig_index, DirectHandle<Map>(), 0);
    isolate->heap()->wasm_canonical_rtts()->set(sig_index.index,
                                                MakeWeak(*rtt));
  }

  MaybeDirectHandle<TrustedManaged<wasm::WasmWrapperHandle>> wrapper_handle;
  if (!v8_flags.wasm_jitless) {
    std::shared_ptr<wasm::WasmWrapperHandle> handle;
    if (sig->parameter_count() <= wasm::kV8MaxWasmFunctionParams &&
        sig->return_count() <= wasm::kV8MaxWasmFunctionReturns) {
      static_assert(wasm::kV8MaxWasmFunctionParams <= kMaxUInt16);
      uint16_t param_count = static_cast<uint16_t>(sig->parameter_count());
      wasm::WasmImportWrapperCache* cache = wasm::GetWasmImportWrapperCache();
      handle =
          cache->GetCompiled(isolate, {wasm::ImportCallKind::kWasmToCapi, sig,
                                       param_count, wasm::kNoSuspend});
      cache->PublishCounterUpdates(isolate);
    } else {
      // Signatures exceeding Wasm parameter or return limits cannot be declared
      // or called from valid Wasm modules; allocate an uncallable sentinel
      // handle so direct C-API invocation still works without compiling a
      // wrapper.
      handle = std::make_shared<wasm::WasmWrapperHandle>(
          kNullAddress, kInvalidWasmSignatureHash);
    }
    wrapper_handle = TrustedManaged<wasm::WasmWrapperHandle>::From(
        isolate, sizeof(wasm::WasmWrapperHandle), std::move(handle));
  }

  DirectHandle<WasmCapiFunctionData> fun_data =
      isolate->factory()->NewWasmCapiFunctionData(callback, wrapper_handle,
                                                  embedder_data, rtt, sig);
  DirectHandle<SharedFunctionInfo> shared =
      isolate->factory()->NewSharedFunctionInfoForWasmCapiFunction(fun_data);
  DirectHandle<JSFunction> result =
      Factory::JSFunctionBuilder{isolate, shared, isolate->native_context()}
          .set_code(BUILTIN_CODE(isolate, Illegal))
          .Build();
  fun_data->internal()->set_external(*result);
  TrustedCast<WasmImportData>(fun_data->internal()->implicit_arg())
      ->set_callable(*result);
  return Cast<WasmCapiFunction>(result);
}

namespace {

DirectHandle<JSFunction> CreateJSFunctionForWasmWrapper(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> instance_data,
    DirectHandle<WasmFuncRef> func_ref,
    DirectHandle<WasmInternalFunction> internal_function, int arity,
    DirectHandle<Code> wrapper, int func_index, wasm::Promise promise) {
  DCHECK(CodeKind::JS_TO_WASM_FUNCTION == wrapper->kind() ||
         (wrapper->is_builtin() &&
          (wrapper->builtin_id() == Builtin::kJSToWasmWrapper ||
#if V8_ENABLE_DRUMBRAKE
           wrapper->builtin_id() == Builtin::kJSToWasmInterpreterWrapper ||
#endif  // V8_ENABLE_DRUMBRAKE
           (promise == wasm::kPromise &&
            wrapper->builtin_id() == Builtin::kWasmPromising) ||
           wrapper->builtin_id() == Builtin::kWasmStressSwitch)));
  Factory* factory = isolate->factory();
  DirectHandle<WasmExportedFunctionData> function_data =
      factory->NewWasmExportedFunctionData(
          instance_data, func_ref, internal_function,
          v8_flags.wasm_wrapper_tiering_budget, promise);

#if V8_ENABLE_DRUMBRAKE
  if (v8_flags.wasm_jitless) {
    const wasm::FunctionSig* function_sig =
        reinterpret_cast<const wasm::FunctionSig*>(internal_function->sig());
    uint32_t aligned_size =
        wasm::WasmBytecode::JSToWasmWrapperPackedArraySize(function_sig);
    bool hasRefArgs = wasm::WasmBytecode::RefArgsCount(function_sig) > 0;
    bool hasRefRets = wasm::WasmBytecode::RefRetsCount(function_sig) > 0;
    function_data->set_packed_args_size(
        wasm::WasmInterpreterRuntime::PackedArgsSizeField::encode(
            aligned_size) |
        wasm::WasmInterpreterRuntime::HasRefArgsField::encode(hasRefArgs) |
        wasm::WasmInterpreterRuntime::HasRefRetsField::encode(hasRefRets));
  }
#endif  // V8_ENABLE_DRUMBRAKE

  DirectHandle<String> name = factory->SizeToString(func_index);
  DirectHandle<SharedFunctionInfo> shared =
      factory->NewSharedFunctionInfoForWasmExportedFunction(name, function_data,
                                                            arity, kAdapt);
  DirectHandle<Map> function_map = isolate->wasm_exported_function_map();

  DirectHandle<NativeContext> context(isolate->native_context());
  DirectHandle<JSFunction> js_function =
      Factory::JSFunctionBuilder{isolate, shared, context}
          .set_map(function_map)
          .set_code(wrapper)
          .Build();

  // According to the spec, exported and promising functions should not have a
  // [[Construct]] method.
  DCHECK(!IsConstructor(*js_function));
  if (instance_data->has_instance_object()) {
    shared->set_script(instance_data->module_object()->script(), kReleaseStore);
  } else {
    shared->set_script(*isolate->factory()->undefined_value(), kReleaseStore);
  }
  return js_function;
}

}  // namespace

DirectHandle<WasmExportedFunction> WasmExportedFunction::New(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> instance_data,
    DirectHandle<WasmFuncRef> func_ref,
    DirectHandle<WasmInternalFunction> internal_function, int arity,
    DirectHandle<Code> export_wrapper, int func_index) {
  DirectHandle<JSFunction> js_function = CreateJSFunctionForWasmWrapper(
      isolate, instance_data, func_ref, internal_function, arity,
      export_wrapper, func_index, wasm::kNoPromise);
  internal_function->set_external(*js_function);
  return Cast<WasmExportedFunction>(js_function);
}

DirectHandle<JSFunction> NewPromisingWasmFunction(
    Isolate* isolate, DirectHandle<WasmExportedFunctionData> data) {
  DirectHandle<WasmTrustedInstanceData> instance_data{data->instance_data(),
                                                      isolate};
  DirectHandle<WasmFuncRef> func_ref{data->func_ref(), isolate};
  DirectHandle<WasmInternalFunction> internal_function{data->internal(),
                                                       isolate};
  const wasm::CanonicalSig* sig = internal_function->sig();
  DirectHandle<Code> wrapper =
      wasm::IsJSCompatibleSignature(sig)
          ? BUILTIN_CODE(isolate, WasmPromising)
          : WasmExportedFunction::GetWrapper(isolate, sig);
  return CreateJSFunctionForWasmWrapper(
      isolate, instance_data, func_ref, internal_function,
      static_cast<int>(sig->parameter_count()), wrapper, data->function_index(),
      wasm::kPromise);
}

// static
std::unique_ptr<char[]> WasmExportedFunction::GetDebugName(
    const wasm::CanonicalSig* sig) {
  constexpr const char kPrefix[] = "js-to-wasm:";
  // prefix + parameters + delimiter + returns + zero byte
  size_t len = strlen(kPrefix) + sig->all().size() + 2;
  auto buffer = base::UniqueArray<char>::New(len);
  memcpy(buffer.begin(), kPrefix, strlen(kPrefix));
  PrintSignature(buffer.subspan(strlen(kPrefix)), sig);
  return buffer.ReleaseData();
}

DirectHandle<Map> CreateStructMap(
    Isolate* isolate, wasm::CanonicalTypeIndex struct_index,
    DirectHandle<Map> opt_rtt_parent, int num_supertypes,
    DirectHandle<NativeContext> opt_native_context) {
  const wasm::CanonicalStructType* type =
      wasm::GetTypeCanonicalizer()->LookupStruct(struct_index);
  const SharedFlag shared =
      SharedFlag(wasm::GetTypeCanonicalizer()->IsShared(struct_index));
  const int inobject_properties = 0;
  int real_instance_size;
  InstanceType instance_type;
  if (type->is_descriptor() && v8_flags.wasm_merged_descriptors) {
    instance_type = WASM_CUSTOM_MAP_TYPE;
    real_instance_size = WasmCustomMap::Size(type);
  } else {
    instance_type = WASM_STRUCT_TYPE;
    real_instance_size = WasmStruct::Size(type);
  }
  // Store the fixed instance size directly in Map::instance_size_in_words_ when
  // it fits (<= 255 tagged words) so HeapObject::SizeFromMap and
  // WasmStruct::GcSafeSize hit their fast path. Always also encode the full
  // size in WasmByte1/WasmByte2 for larger structs.
  const int map_instance_size = WasmStruct::MapInstanceSize(real_instance_size);
  // TODO(jkummerow): If NO_ELEMENTS were supported, we could use that here.
  const ElementsKind elements_kind = TERMINAL_FAST_ELEMENTS_KIND;
  const uint32_t tagged_field_mask =
      WasmStruct::ComputeTaggedFieldMask(type, instance_type);
  // If we had a CanonicalHeapType, we could use that here.
  wasm::CanonicalValueType heaptype = wasm::CanonicalValueType::Ref(
      struct_index, shared, wasm::RefTypeKind::kStruct);
  DirectHandle<WasmTypeInfo> type_info =
      isolate->factory()->NewWasmStructTypeInfo(
          heaptype, tagged_field_mask, opt_rtt_parent, num_supertypes, shared);
  DirectHandle<Map> map;
  // TODO(manoskouk): Combine `shared` with contextful maps.
  if (shared) {
    map = isolate->factory()->NewMapWithMetaMap(
        isolate->factory()->meta_map(), instance_type, map_instance_size,
        elements_kind, inobject_properties, AllocationType::kSharedMap);
  } else if (opt_native_context.is_null()) {
    map = isolate->factory()->NewContextlessMap(
        instance_type, map_instance_size, elements_kind, inobject_properties);
  } else {
    DCHECK(!v8_flags.wasm_merged_descriptors);
    map = isolate->factory()->NewContextfulMap(
        opt_native_context, instance_type, map_instance_size, elements_kind,
        inobject_properties);
  }
  SharedObjectConditionalSafePublishGuard publish_guard(*map, shared);
  map->set_wasm_type_info(*type_info);
  map->set_is_extensible(false);
  WasmStruct::EncodeInstanceSizeInMap(real_instance_size, *map);
  return map;
}

DirectHandle<Map> CreateArrayMap(Isolate* isolate,
                                 wasm::CanonicalTypeIndex array_index,
                                 DirectHandle<Map> opt_rtt_parent,
                                 int num_supertypes) {
  const wasm::CanonicalArrayType* type =
      wasm::GetTypeCanonicalizer()->LookupArray(array_index);
  wasm::CanonicalValueType element_type = type->element_type();
  const SharedFlag shared =
      SharedFlag(wasm::GetTypeCanonicalizer()->IsShared(array_index));
  const int inobject_properties = 0;
  const int map_instance_size = kVariableSizeSentinel;
  const InstanceType instance_type = WASM_ARRAY_TYPE;
  const ElementsKind elements_kind = TERMINAL_FAST_ELEMENTS_KIND;
  wasm::CanonicalValueType heaptype = wasm::CanonicalValueType::Ref(
      array_index, shared, wasm::RefTypeKind::kArray);
  DirectHandle<WasmTypeInfo> type_info = isolate->factory()->NewWasmTypeInfo(
      heaptype, element_type, opt_rtt_parent, num_supertypes, shared);

  DirectHandle<Map> map =
      shared ? isolate->factory()->NewMapWithMetaMap(
                   isolate->factory()->meta_map(), instance_type,
                   map_instance_size, elements_kind, inobject_properties,
                   AllocationType::kSharedMap)
             : isolate->factory()->NewContextlessMap(
                   instance_type, map_instance_size, elements_kind,
                   inobject_properties);
  SharedObjectConditionalSafePublishGuard publish_guard(*map, shared);
  map->set_wasm_type_info(*type_info);
  map->SetInstanceDescriptors(*isolate->factory()->empty_descriptor_array(), 0,
                              SKIP_WRITE_BARRIER);
  map->set_is_extensible(false);
  WasmArray::EncodeElementSizeInMap(element_type.value_kind_size(), *map);
  return map;
}

DirectHandle<Map> CreateFuncRefMap(Isolate* isolate,
                                   wasm::CanonicalTypeIndex type,
                                   DirectHandle<Map> opt_rtt_parent,
                                   int num_supertypes) {
  const int inobject_properties = 0;
  const InstanceType instance_type = WASM_FUNC_REF_TYPE;
  const ElementsKind elements_kind = TERMINAL_FAST_ELEMENTS_KIND;
  const wasm::CanonicalValueType no_array_element = wasm::kWasmBottom;
  wasm::CanonicalValueType heaptype = wasm::CanonicalValueType::Ref(
      type, SharedFlag{false}, wasm::RefTypeKind::kFunction);
  DirectHandle<WasmTypeInfo> type_info = isolate->factory()->NewWasmTypeInfo(
      heaptype, no_array_element, opt_rtt_parent, num_supertypes,
      SharedFlag{false});
  constexpr int kInstanceSize = WasmFuncRef::kSize;
  DirectHandle<Map> map = isolate->factory()->NewContextlessMap(
      instance_type, kInstanceSize, elements_kind, inobject_properties,
      AllocationType::kMap);
  map->set_wasm_type_info(*type_info);
  return map;
}

DirectHandle<Map> CreateContRefMap(Isolate* isolate,
                                   wasm::CanonicalTypeIndex type) {
  const int inobject_properties = 0;
  const InstanceType instance_type = WASM_CONTINUATION_OBJECT_TYPE;
  const ElementsKind elements_kind = TERMINAL_FAST_ELEMENTS_KIND;
  const wasm::CanonicalValueType no_array_element = wasm::kWasmBottom;
  wasm::CanonicalValueType heaptype = wasm::CanonicalValueType::Ref(
      type, SharedFlag{false}, wasm::RefTypeKind::kCont);
  DirectHandle<WasmTypeInfo> type_info = isolate->factory()->NewWasmTypeInfo(
      heaptype, no_array_element, {}, 0, SharedFlag{false});
  constexpr int kInstanceSize = WasmContinuationObject::kSize;
  DCHECK_EQ(kInstanceSize,
            Cast<Map>(isolate->root(RootIndex::kWasmContinuationObjectMap))
                ->instance_size());
  DirectHandle<Map> map = isolate->factory()->NewContextlessMap(
      instance_type, kInstanceSize, elements_kind, inobject_properties,
      AllocationType::kMap);
  map->set_wasm_type_info(*type_info);
  return map;
}

bool WasmExternalFunction::IsWasmExternalFunction(Tagged<Object> object) {
  return WasmExportedFunction::IsWasmExportedFunction(object) ||
         WasmCapiFunction::IsWasmCapiFunction(object);
}

DirectHandle<WasmExceptionTag> WasmExceptionTag::New(Isolate* isolate,
                                                     int index) {
  return isolate->factory()->New<WasmExceptionTag, AllocationType::kOld>(index);
}

namespace {
// Tries to canonicalize a HeapNumber to an i31ref Smi. If it fails, tries to
// share the input if necessary; otherwise returns the original HeapNumber.
DirectHandle<Object> CanonicalizeHeapNumber(DirectHandle<Object> number,
                                            Isolate* isolate,
                                            SharedFlag is_shared) {
  auto heap_number = Cast<HeapNumber>(number);
  double double_value = heap_number->value();
  if (double_value >= wasm::kInt31MinValue &&
      double_value <= wasm::kInt31MaxValue && !IsMinusZero(double_value) &&
      double_value == FastI2D(FastD2I(double_value))) {
    return direct_handle(Smi::FromInt(FastD2I(double_value)), isolate);
  }
  if (is_shared && !HeapLayout::InAnySharedSpace(*heap_number)) {
    return isolate->factory()->NewHeapNumber<AllocationType::kSharedOld>(
        double_value);
  }
  return number;
}

// Tries to canonicalize a Smi into an i31 Smi. Returns a HeapNumber if it
// fails.
DirectHandle<Object> CanonicalizeSmi(DirectHandle<Object> smi, Isolate* isolate,
                                     SharedFlag is_shared) {
  if constexpr (SmiValuesAre31Bits()) return smi;

  int32_t value = Cast<Smi>(*smi).value();

  if (value <= wasm::kInt31MaxValue && value >= wasm::kInt31MinValue) {
    return smi;
  } else if (is_shared) {
    return isolate->factory()->NewHeapNumber<AllocationType::kSharedOld>(value);
  } else {
    return isolate->factory()->NewHeapNumber(value);
  }
}
}  // namespace

namespace wasm {
namespace {
inline bool CheckExpectedSharedness(Isolate* isolate,
                                    DirectHandle<Object> value,
                                    CanonicalValueType expected,
                                    const char** error_message) {
  if (v8_flags.wasm_shared && (*value).IsHeapObject()) {
    Tagged<HeapObject> heap_obj = (*value).cast<HeapObject>();
    if (expected.is_shared() && !HeapLayout::InAnySharedSpace(heap_obj)) {
      *error_message = "unshared object is not allowed for shared heap types";
      return false;
    } else if (!expected.is_shared() &&
               HeapLayout::InWritableSharedSpace(heap_obj)) {
      *error_message = "shared object is not allowed for unshared heap types";
      return false;
    }
  }
  return true;
}

inline bool ConvertToSharedIfExpected(Isolate* isolate,
                                      DirectHandle<Object>* value,
                                      CanonicalValueType expected,
                                      const char** error_message) {
  if (v8_flags.wasm_shared && expected.is_shared() &&
      (**value).IsHeapObject()) {
    Tagged<HeapObject> heap_obj = (**value).cast<HeapObject>();
    if (!HeapLayout::InAnySharedSpace(heap_obj)) {
      if (!Object::Share(isolate, *value, ShouldThrow::kDontThrow)
               .ToHandle(value)) {
        *error_message = "unshared object is not allowed for shared heap types";
        return false;
      }
    }
  }
  return true;
}

inline DirectHandle<WasmCustomMap> UnwrapCustomMap(Isolate* isolate,
                                                   DirectHandle<Object> value) {
  DCHECK(IsWasmCustomMapWrapper(*value));
  DirectHandle<WasmCustomMapWrapper> obj = Cast<WasmCustomMapWrapper>(value);
  return direct_handle(obj->wrapped(), isolate);
}
}  // namespace

MaybeDirectHandle<Object> JSToWasmObject(Isolate* isolate,
                                         DirectHandle<Object> value,
                                         CanonicalValueType expected,
                                         const char** error_message) {
  DCHECK(expected.is_ref());
  if (expected.is_nullable() && IsNull(*value)) {
    if (expected.is_abstract_ref()) {
      switch (expected.generic_kind()) {
        case GenericKind::kStringViewWtf8:
          *error_message = "stringview_wtf8 has no JS representation";
          return {};
        case GenericKind::kStringViewWtf16:
          *error_message = "stringview_wtf16 has no JS representation";
          return {};
        case GenericKind::kStringViewIter:
          *error_message = "stringview_iter has no JS representation";
          return {};
        case GenericKind::kExn:
          *error_message = "invalid type (ref null exn)";
          return {};
        case GenericKind::kNoExn:
          *error_message = "invalid type (ref null noexn)";
          return {};
        case GenericKind::kNoCont:
          *error_message = "invalid type (ref null nocont)";
          return {};
        case GenericKind::kCont:
          *error_message = "invalid type (ref null cont)";
          return {};
        case GenericKind::kWaitqueue:
          *error_message = "waitqueue has no JS representation";
          return {};
        default:
          break;
      }
    }
    return expected.use_wasm_null() ? isolate->factory()->wasm_null() : value;
  }
  if (expected.has_index()) {
    CanonicalTypeIndex canonical_index = expected.ref_index();
    auto type_canonicalizer = GetWasmEngine()->type_canonicalizer();

    if (WasmExportedFunction::IsWasmExportedFunction(*value)) {
      Tagged<WasmExportedFunction> function =
          Cast<WasmExportedFunction>(*value);
      CanonicalTypeIndex real_type_index = function->shared()
                                               ->wasm_exported_function_data()
                                               ->internal()
                                               ->sig()
                                               ->index();
      if (!type_canonicalizer->IsCanonicalSubtype(real_type_index, expected)) {
        *error_message =
            "assigned exported function has to be a subtype of the "
            "expected type";
        return {};
      }
      return direct_handle(Cast<WasmExternalFunction>(*value)->func_ref(),
                           isolate);
    } else if (WasmCapiFunction::IsWasmCapiFunction(*value)) {
      if (!Cast<WasmCapiFunction>(*value)->MatchesSignature(canonical_index)) {
        *error_message =
            "assigned C API function has to be a subtype of the expected "
            "type";
        return {};
      }
      return direct_handle(Cast<WasmExternalFunction>(*value)->func_ref(),
                           isolate);
    } else if (IsWasmStruct(*value) || IsWasmArray(*value)) {
      DirectHandle<WasmObject> wasm_obj = Cast<WasmObject>(value);
      Tagged<WasmTypeInfo> type_info = wasm_obj->map()->wasm_type_info();
      CanonicalTypeIndex actual_type = type_info->type_index();
      if (!type_canonicalizer->IsCanonicalSubtype(actual_type, expected)) {
        *error_message = "object is not a subtype of expected type";
        return {};
      }
      return value;
    } else if (IsWasmCustomMapWrapper(*value)) {
      DirectHandle<WasmCustomMap> wasm_obj = UnwrapCustomMap(isolate, value);
      Tagged<WasmTypeInfo> type_info = wasm_obj->map()->wasm_type_info();
      CanonicalTypeIndex actual_type = type_info->type_index();
      if (!type_canonicalizer->IsCanonicalSubtype(actual_type, expected)) {
        *error_message = "object is not a subtype of expected type";
        return {};
      }
      return wasm_obj;
    } else {
      *error_message = "JS object does not match expected wasm type";
      return {};
    }
  }

  switch (expected.generic_kind()) {
    case GenericKind::kFunc: {
      if (!WasmExternalFunction::IsWasmExternalFunction(*value)) {
        *error_message =
            "function-typed object must be null (if nullable) or a Wasm "
            "function object";
        return {};
      }
      return direct_handle(Cast<WasmExternalFunction>(*value)->func_ref(),
                           isolate);
    }
    case GenericKind::kExtern: {
      if (!ConvertToSharedIfExpected(isolate, &value, expected,
                                     error_message)) {
        return {};
      }
      if (!IsNull(*value)) return value;
      *error_message = "null is not allowed for (ref extern)";
      return {};
    }
    case GenericKind::kAny: {
      if (IsSmi(*value)) {
        return CanonicalizeSmi(value, isolate, expected.is_shared());
      }
      if (IsHeapNumber(*value)) {
        return CanonicalizeHeapNumber(value, isolate, expected.is_shared());
      }
      if (!ConvertToSharedIfExpected(isolate, &value, expected,
                                     error_message)) {
        return {};
      }
      if (IsWasmCustomMapWrapper(*value)) {
        return UnwrapCustomMap(isolate, value);
      }
      if (!IsNull(*value)) return value;
      *error_message = "null is not allowed for (ref any)";
      return {};
    }
    case GenericKind::kExn:
      *error_message = "invalid type (ref exn)";
      return {};
    case GenericKind::kCont:
      *error_message = "invalid type (ref cont)";
      return {};
    case GenericKind::kStruct: {
      if (!CheckExpectedSharedness(isolate, value, expected, error_message)) {
        return {};
      }
      if (IsWasmStruct(*value)) {
        return value;
      }
      if (IsWasmCustomMapWrapper(*value)) {
        return UnwrapCustomMap(isolate, value);
      }
      *error_message =
          "structref object must be null (if nullable) or a wasm struct";
      return {};
    }
    case GenericKind::kArray: {
      if (!CheckExpectedSharedness(isolate, value, expected, error_message)) {
        return {};
      }
      if (IsWasmArray(*value)) {
        return value;
      }
      *error_message =
          "arrayref object must be null (if nullable) or a wasm array";
      return {};
    }
    case GenericKind::kEq: {
      if (IsSmi(*value)) {
        DirectHandle<Object> truncated =
            CanonicalizeSmi(value, isolate, expected.is_shared());
        if (IsSmi(*truncated)) return truncated;
      } else if (IsHeapNumber(*value)) {
        DirectHandle<Object> truncated =
            CanonicalizeHeapNumber(value, isolate, expected.is_shared());
        if (IsSmi(*truncated)) return truncated;
      } else if (IsWasmStruct(*value) || IsWasmArray(*value)) {
        if (!CheckExpectedSharedness(isolate, value, expected, error_message)) {
          return {};
        }
        return value;
      } else if (IsWasmCustomMapWrapper(*value)) {
        if (!CheckExpectedSharedness(isolate, value, expected, error_message)) {
          return {};
        }
        return UnwrapCustomMap(isolate, value);
      }
      *error_message =
          "eqref object must be null (if nullable), or a wasm "
          "struct/array, or a Number that fits in i31ref range";
      return {};
    }
    case GenericKind::kI31: {
      if (IsSmi(*value)) {
        DirectHandle<Object> truncated =
            CanonicalizeSmi(value, isolate, expected.is_shared());
        if (IsSmi(*truncated)) return truncated;
      } else if (IsHeapNumber(*value)) {
        DirectHandle<Object> truncated =
            CanonicalizeHeapNumber(value, isolate, expected.is_shared());
        if (IsSmi(*truncated)) return truncated;
      }
      *error_message =
          "i31ref object must be null (if nullable) or a Number that fits "
          "in i31ref range";
      return {};
    }
    case GenericKind::kString:
      if (IsString(*value)) return value;
      *error_message = "wrong type (expected a string)";
      return {};
    case GenericKind::kStringViewWtf8:
      *error_message = "stringview_wtf8 has no JS representation";
      return {};
    case GenericKind::kStringViewWtf16:
      *error_message = "stringview_wtf16 has no JS representation";
      return {};
    case GenericKind::kStringViewIter:
      *error_message = "stringview_iter has no JS representation";
      return {};
    case GenericKind::kWaitqueue:
      *error_message = "waitqueue has no JS representation";
      return {};
    case GenericKind::kNoFunc:
    case GenericKind::kNoExtern:
    case GenericKind::kNoExn:
    case GenericKind::kNoCont:
    case GenericKind::kNoWaitqueue:
    case GenericKind::kNone: {
      *error_message = "only null allowed for null types";
      return {};
    }
    case GenericKind::kVoid:
    case GenericKind::kTop:
    case GenericKind::kBottom:
    case GenericKind::kExternString:
      break;
  }
  // Safely catch any corrupted values read from the sandbox. As of this
  // writing, callers ensure as well that no invalid types get here, but
  // it doesn't hurt to be explicit for future robustness.
  UNREACHABLE();
}

// Utility which canonicalizes {expected} in addition.
MaybeDirectHandle<Object> JSToWasmObject(Isolate* isolate,
                                         const WasmModule* module,
                                         DirectHandle<Object> value,
                                         ValueType unsafe_expected_type,
                                         const char** error_message) {
  CanonicalValueType canonical;
  if (unsafe_expected_type.has_index()) {
    SBXCHECK(module != nullptr &&
             module->has_type(unsafe_expected_type.ref_index()));
    canonical = module->canonical_type(unsafe_expected_type);
  } else {
    // Some code paths did check this before, but to be on the safe side we
    // check again here.
    SBXCHECK(unsafe_expected_type.is_valid());
    canonical = CanonicalValueType{unsafe_expected_type};
  }
  return JSToWasmObject(isolate, value, canonical, error_message);
}

DirectHandle<Object> WasmToJSObject(Isolate* isolate,
                                    DirectHandle<Object> value,
                                    UnshareStringsMode unshare_strings) {
  if (IsWasmNull(*value)) {
    return direct_handle(ReadOnlyRoots(isolate).null_value(), isolate);
  }
#ifdef V8_IS_TSAN
  if (IsHeapObject(*value) &&
      HeapLayout::InWritableSharedSpace(Cast<HeapObject>(*value))) {
    TSAN_ACQUIRE(Cast<HeapObject>(*value).address());
  }
#endif
  if (IsWasmFuncRef(*value)) {
    DirectHandle<WasmInternalFunction> internal(
        Cast<WasmFuncRef>(value)->internal(isolate), isolate);
    Tagged<JSFunction> external;
    if (internal->try_get_external(&external)) {
      return direct_handle(external, isolate);
    }
    // Slow path:
    return WasmInternalFunction::GetOrCreateExternal(internal);
  }
  if (IsString(*value)) {
    if (unshare_strings) {
      DirectHandle<String> string = Cast<String>(value);
      if (HeapLayout::InWritableSharedSpace(*string)) {
        return String::Unshare(isolate, string);
      }
    }
  } else if (IsWasmCustomMap(*value)) {
    DirectHandle<WasmCustomMap> map = Cast<WasmCustomMap>(value);
    Tagged<Object> maybe_wrapper = map->js_wrapper();
    if (!IsNull(maybe_wrapper)) return direct_handle(maybe_wrapper, isolate);
    return WasmCustomMap::CreateJSWrapper(isolate, map);
  }
  return value;
}

// For shared i64 arrays each element needs to be 8-byte aligned for atomic
// accesses, and shared arrays are allocated using kDoubleAligned. Therefore the
// shared WasmArray header size must be a multiple of 8 bytes.
// LINT.IfChange
static_assert(WasmArray::HeaderSize(SharedFlag{true}) % kDoubleSize == 0);
// LINT.ThenChange(/src/objects/objects-inl.h, /src/builtins/wasm.tq)

}  // namespace wasm

}  // namespace internal
}  // namespace v8

#include "src/objects/object-macros-undef.h"
#undef TRACE_IFT

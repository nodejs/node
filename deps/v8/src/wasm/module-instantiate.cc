// Copyright 2019 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/module-instantiate.h"

#include <inttypes.h>
#include <stdint.h>

#include <optional>

#include "src/codegen/compiler.h"
#include "src/compiler/fast-api-calls.h"
#include "src/compiler/wasm-compiler.h"
#include "src/handles/handle-scope-implementer-inl.h"
#include "src/heap/parked-scope-inl.h"
#include "src/logging/counters-scopes.h"
#include "src/logging/metrics.h"
#include "src/numbers/conversions-inl.h"
#include "src/objects/descriptor-array-inl.h"
#include "src/objects/js-array-buffer-inl.h"
#include "src/objects/managed.h"
#include "src/objects/object-conversions-inl.h"
#include "src/objects/property-descriptor.h"
#include "src/sandbox/trusted-pointer-scope.h"
#include "src/tracing/trace-event.h"
#include "src/utils/utils.h"
#include "src/wasm/code-space-access.h"
#include "src/wasm/compilation-environment-inl.h"
#include "src/wasm/constant-expression-interface.h"
#include "src/wasm/module-compiler.h"
#include "src/wasm/module-decoder-impl.h"
#include "src/wasm/pgo.h"
#include "src/wasm/wasm-code-pointer-table-inl.h"
#include "src/wasm/wasm-constants.h"
#include "src/wasm/wasm-engine-globals.h"
#include "src/wasm/wasm-import-wrapper-cache.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-objects-inl.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/wasm/wasm-stack-wrapper-cache.h"
#include "src/wasm/wasm-subtyping.h"

#ifdef V8_USE_SIMULATOR_WITH_GENERIC_C_CALLS
#include "src/execution/simulator-base.h"
#endif  // V8_USE_SIMULATOR_WITH_GENERIC_C_CALLS

#define TRACE(...)                                          \
  do {                                                      \
    if (v8_flags.trace_wasm_instances) PrintF(__VA_ARGS__); \
  } while (false)

namespace v8::internal::wasm {

DirectHandle<Map> GetOrCreateCanonicalMap(
    Isolate* isolate, CanonicalTypeIndex canonical_type_index,
    RefTypeKind type_kind, SharedFlag is_shared, DirectHandle<Map> rtt_parent,
    int num_supertypes) {
  DCHECK_EQ(rtt_parent.is_null(), num_supertypes == 0);
  DCHECK_EQ(is_shared, GetTypeCanonicalizer()->IsShared(canonical_type_index));
  DCHECK_EQ(num_supertypes, GetTypeCanonicalizer()->GetSubtypingDepth_Slow(
                                canonical_type_index));

  // Try to find the canonical map for this type in the isolate store.
  Tagged<WeakFixedArray> canonical_rtts =
      isolate->heap()->wasm_canonical_rtts();
  DCHECK_GT(canonical_rtts->length().value(), canonical_type_index.index);
  Tagged<MaybeObject> maybe_canonical_map =
      canonical_rtts->get(canonical_type_index.index);
  if (!maybe_canonical_map.IsCleared()) {
    return direct_handle(
        Cast<Map>(maybe_canonical_map.GetHeapObjectAssumeWeak()), isolate);
  }

  Isolate* shared_space_isolate = nullptr;
  // Another thread may cause shared GC while holding this mutex. We have to use
  // a safepoint-aware MutexGuard here, otherwise the GC might wait forever on
  // this blocked thread.
  std::optional<ParkedMutexGuard> lock;
  if (is_shared) {
    shared_space_isolate = isolate->shared_space_isolate();
    lock.emplace(isolate->main_thread_local_isolate(),
                 shared_space_isolate->wasm_shared_canonical_types_mutex());
    Tagged<WeakFixedArray> shared_canonical_rtts =
        shared_space_isolate->heap()->wasm_shared_canonical_rtts();
    DCHECK_GT(shared_canonical_rtts->length().value(),
              canonical_type_index.index);
    Tagged<MaybeObject> maybe_shared_canonical_map =
        shared_canonical_rtts->get(canonical_type_index.index);
    if (!maybe_shared_canonical_map.IsCleared()) {
      isolate->heap()->wasm_canonical_rtts()->set(canonical_type_index.index,
                                                  maybe_shared_canonical_map);
      return direct_handle(
          Cast<Map>(maybe_shared_canonical_map.GetHeapObjectAssumeWeak()),
          isolate);
    }
  }

  DirectHandle<Map> map;
  switch (type_kind) {
    case RefTypeKind::kStruct: {
      DirectHandle<NativeContext> context_independent;
      map = CreateStructMap(isolate, canonical_type_index, rtt_parent,
                            num_supertypes, context_independent);
      break;
    }
    case RefTypeKind::kArray:
      map = CreateArrayMap(isolate, canonical_type_index, rtt_parent,
                           num_supertypes);
      break;
    case RefTypeKind::kFunction:
      map = CreateFuncRefMap(isolate, canonical_type_index, rtt_parent,
                             num_supertypes);
      break;
    case RefTypeKind::kCont:
      map = CreateContRefMap(isolate, canonical_type_index);
      break;
    case RefTypeKind::kOther:
      UNREACHABLE();
  }
  isolate->heap()->wasm_canonical_rtts()->set(canonical_type_index.index,
                                              MakeWeak(*map));
  if (is_shared) {
    shared_space_isolate->heap()->wasm_shared_canonical_rtts()->set(
        canonical_type_index.index, MakeWeak(*map));
  }
  return map;
}

void CreateMapForType(Isolate* isolate, const WasmModule* module,
                      ModuleTypeIndex type_index,
                      DirectHandle<FixedArray> maps) {
  CanonicalTypeIndex canonical_type_index =
      module->canonical_type_id(type_index);

  // Fast path: check the isolate store before resolving supertypes or creating
  // handles.
  Tagged<WeakFixedArray> canonical_rtts =
      isolate->heap()->wasm_canonical_rtts();
  DCHECK_GT(canonical_rtts->length().value(), canonical_type_index.index);
  Tagged<MaybeObject> maybe_canonical_map =
      canonical_rtts->get(canonical_type_index.index);
  if (!maybe_canonical_map.IsCleared()) {
    maps->set(type_index.index, maybe_canonical_map.GetHeapObjectAssumeWeak());
    return;
  }

  const TypeDefinition& type = module->type(type_index);
  int num_supertypes = type.subtyping_depth;
  DirectHandle<Map> rtt_parent;
  ModuleTypeIndex supertype = type.supertype;
  if (supertype.valid()) {
    // Validation guarantees that supertypes have lower indices, and we
    // create maps in order, so the supertype map must exist already.
    DCHECK_LT(supertype.index, type_index.index);
    DCHECK(IsMap(maps->get(supertype.index)));
    DCHECK_EQ(num_supertypes, module->type(supertype).subtyping_depth + 1);
    rtt_parent = direct_handle(Cast<Map>(maps->get(supertype.index)), isolate);
  }
  DirectHandle<Map> map = GetOrCreateCanonicalMap(
      isolate, canonical_type_index, static_cast<RefTypeKind>(type.kind),
      type.is_shared, rtt_parent, num_supertypes);
  maps->set(type_index.index, *map);
}

namespace {

bool IsStringRef(wasm::CanonicalValueType type) {
  // We could use {type == kWasmStringRef} for simplicity, but that would
  // reject non-nullable types.
  return type.is_abstract_ref() && !type.is_shared() &&
         type.generic_kind() == GenericKind::kString;
}

bool IsExternRef(wasm::CanonicalValueType type) {
  // We could use {type == kWasmExternRef} for simplicity, but that would
  // reject non-nullable types.
  return type.is_abstract_ref() && !type.is_shared() &&
         type.generic_kind() == GenericKind::kExtern;
}

bool IsStringOrExternRef(wasm::CanonicalValueType type) {
  return IsStringRef(type) || IsExternRef(type);
}

#ifdef V8_ENABLE_TURBOFAN
bool CompareWithNormalizedCType(const CTypeInfo& info,
                                CanonicalValueType expected,
                                CFunctionInfo::Int64Representation int64_rep) {
  switch (info.GetType()) {
    case CTypeInfo::Type::kVoid:
      return false;
    case CTypeInfo::Type::kBool:
      // Wasm representation of bool is i32 instead of i1.
      return expected == kWasmI32;
    case CTypeInfo::Type::kInt32:
    case CTypeInfo::Type::kUint32:
      return expected == kWasmI32;
    case CTypeInfo::Type::kInt64:
    case CTypeInfo::Type::kUint64:
      if (int64_rep == CFunctionInfo::Int64Representation::kBigInt) {
        return expected == kWasmI64;
      }
      DCHECK_EQ(int64_rep, CFunctionInfo::Int64Representation::kNumber);
      return expected == kWasmI32 || expected == kWasmF32 ||
             expected == kWasmF64;
    case CTypeInfo::Type::kFloat32:
      return expected == kWasmF32;
    case CTypeInfo::Type::kFloat64:
      return expected == kWasmF64;
    case CTypeInfo::Type::kV8Value:
      // Only unshared externref is guaranteed to hold a valid JS value (never
      // WasmNull or internal Wasm objects like WasmFuncRef/WasmCustomMap).
      return IsExternRef(expected);
    case CTypeInfo::Type::kUint8:
    case CTypeInfo::Type::kPointer:
    case CTypeInfo::Type::kSeqOneByteString:
    case CTypeInfo::Type::kApiObject:
    case CTypeInfo::Type::kAny:
      // Not supported in WebAssembly fast API calls.
      return false;
  }
  UNREACHABLE();
}
#endif

enum class ReceiverKind { kFirstParamIsReceiver, kAnyReceiver };

#ifdef V8_ENABLE_TURBOFAN
bool IsFastCallSupportedSignature(const v8::CFunctionInfo* sig) {
  switch (sig->ReturnInfo().GetType()) {
    case CTypeInfo::Type::kVoid:
    case CTypeInfo::Type::kBool:
    case CTypeInfo::Type::kInt32:
    case CTypeInfo::Type::kUint32:
    case CTypeInfo::Type::kInt64:
    case CTypeInfo::Type::kUint64:
    case CTypeInfo::Type::kFloat32:
    case CTypeInfo::Type::kFloat64:
      break;
    case CTypeInfo::Type::kUint8:
    case CTypeInfo::Type::kPointer:
    case CTypeInfo::Type::kV8Value:
    case CTypeInfo::Type::kSeqOneByteString:
    case CTypeInfo::Type::kApiObject:
    case CTypeInfo::Type::kAny:
      return false;
  }
  for (unsigned int i = 0; i < sig->ArgumentCount(); ++i) {
    // In WebAssembly, we don't support any flags on arguments.
    auto flags = static_cast<std::underlying_type_t<CTypeInfo::Flags>>(
        sig->ArgumentInfo(i).GetFlags());
    if (flags != 0) {
      return false;
    }
    if (sig->ArgumentInfo(i).GetType() == CTypeInfo::Type::kPointer) {
      return false;
    }
  }
  return compiler::fast_api_call::CanOptimizeFastSignature(sig);
}
#endif

std::optional<CFunctionWithSignature> FindSupportedWasmFastApiFunction(
    Isolate* isolate, const wasm::CanonicalSig* expected_sig,
    Tagged<SharedFunctionInfo> shared,
    Tagged<FunctionTemplateInfo> api_func_data, ReceiverKind receiver_kind,
    bool only_first_allowed) {
#ifdef V8_ENABLE_TURBOFAN
  const uint32_t c_funcs_count = api_func_data->GetCFunctionsCount();
  if (c_funcs_count == 0) {
    return std::nullopt;
  }
  if (receiver_kind == ReceiverKind::kAnyReceiver &&
      !api_func_data->accept_any_receiver()) {
    return std::nullopt;
  }
  if (receiver_kind == ReceiverKind::kAnyReceiver &&
      !IsUndefined(api_func_data->signature())) {
    // TODO(wasm): CFunctionInfo* signature check.
    return std::nullopt;
  }

  const auto log_imported_function_mismatch =
      [&shared, isolate](uint32_t func_index, const char* reason) {
        if (v8_flags.trace_opt) {
          CodeTracer::Scope scope(isolate->GetCodeTracer());
          PrintF(scope.file(), "[disabled optimization for ");
          ShortPrint(shared, scope.file());
          PrintF(scope.file(),
                 " for C function %" PRIu32
                 ", reason: the signature of the imported function in the Wasm "
                 "module doesn't match that of the Fast API function (%s)]\n",
                 func_index, reason);
        }
      };

  // C functions only have one return value.
  if (expected_sig->return_count() > 1) {
    // Here and below, we log when the function we call is declared as an Api
    // function but we cannot optimize the call, which might be unexpected. In
    // that case we use the "slow" path making a normal Wasm->JS call and
    // calling the "slow" callback specified in FunctionTemplate::New().
    log_imported_function_mismatch(0, "too many return values");
    return std::nullopt;
  }

  for (uint32_t c_func_id = 0; c_func_id < c_funcs_count; ++c_func_id) {
    if (only_first_allowed && c_func_id > 0) break;

    const CFunctionWithSignature c_func =
        api_func_data->GetCFunction(c_func_id);
    const CFunctionInfo* info = c_func.signature;
    if (!IsFastCallSupportedSignature(info)) {
      log_imported_function_mismatch(c_func_id,
                                     "signature not supported by the fast API");
      continue;
    }

    CTypeInfo return_info = info->ReturnInfo();
    // Unsupported if return type doesn't match.
    if (expected_sig->return_count() == 0 &&
        return_info.GetType() != CTypeInfo::Type::kVoid) {
      log_imported_function_mismatch(c_func_id, "too few return values");
      continue;
    }
    // Unsupported if return type doesn't match.
    if (expected_sig->return_count() == 1) {
      if (return_info.GetType() == CTypeInfo::Type::kVoid) {
        log_imported_function_mismatch(c_func_id, "too many return values");
        continue;
      }
      if (!CompareWithNormalizedCType(return_info, expected_sig->GetReturn(0),
                                      info->GetInt64Representation())) {
        log_imported_function_mismatch(c_func_id, "mismatching return value");
        continue;
      }
    }

    if (receiver_kind == ReceiverKind::kFirstParamIsReceiver) {
      if (expected_sig->parameter_count() < 1) {
        log_imported_function_mismatch(
            c_func_id, "at least one parameter is needed as the receiver");
        continue;
      }
      if (!IsExternRef(expected_sig->GetParam(0))) {
        log_imported_function_mismatch(c_func_id,
                                       "the receiver has to be an externref");
        continue;
      }
    }

    int param_offset =
        receiver_kind == ReceiverKind::kFirstParamIsReceiver ? 1 : 0;
    // Unsupported if arity doesn't match.
    if (expected_sig->parameter_count() - param_offset !=
        info->ArgumentCount() - 1) {
      log_imported_function_mismatch(c_func_id, "mismatched arity");
      continue;
    }
    // Unsupported if any argument types don't match.
    bool param_mismatch = false;
    for (unsigned int i = 0; i < expected_sig->parameter_count() - param_offset;
         ++i) {
      int sig_index = i + param_offset;
      // Arg 0 is the receiver, skip over it since either the receiver does not
      // matter, or we already checked it above.
      CTypeInfo arg = info->ArgumentInfo(i + 1);
      if (!CompareWithNormalizedCType(arg, expected_sig->GetParam(sig_index),
                                      info->GetInt64Representation())) {
        log_imported_function_mismatch(c_func_id, "parameter type mismatch");
        param_mismatch = true;
        break;
      }
      if (static_cast<uint8_t>(arg.GetFlags()) &
          static_cast<uint8_t>(CTypeInfo::Flags::kClampBit)) {
        // TODO(crbug.com/445104991): Support clamped arguments.
        log_imported_function_mismatch(c_func_id, "clamp not supported");
        param_mismatch = true;
        break;
      }
    }
    if (param_mismatch) {
      continue;
    }
    return c_func;
  }
#endif
  return std::nullopt;
}

bool ResolveBoundJSFastApiFunction(const wasm::CanonicalSig* expected_sig,
                                   DirectHandle<JSReceiver> callable) {
  Isolate* isolate = Isolate::Current();

  DirectHandle<JSFunction> target;
  if (IsJSBoundFunction(*callable)) {
    auto bound_target = Cast<JSBoundFunction>(callable);
    // Nested bound functions and arguments not supported yet.
    if (bound_target->bound_arguments()->length().value() > 0) {
      return false;
    }
    if (IsJSBoundFunction(bound_target->bound_target_function())) {
      return false;
    }
    DirectHandle<JSReceiver> bound_target_function(
        bound_target->bound_target_function(), isolate);
    if (!IsJSFunction(*bound_target_function)) {
      return false;
    }
    target = Cast<JSFunction>(bound_target_function);
  } else if (IsJSFunction(*callable)) {
    target = Cast<JSFunction>(callable);
  } else {
    return false;
  }

  Tagged<SharedFunctionInfo> shared = target->shared();
  if (!shared->IsApiFunction()) {
    return false;
  }
  // The fast API call wrapper currently does not support function overloading.
  // Therefore, if the matching function is not function 0, the fast API cannot
  // be used.
  return v8_flags.wasm_unsafe_fast_api_wrapper &&
         FindSupportedWasmFastApiFunction(
             isolate, expected_sig, shared, shared->api_func_data(),
             ReceiverKind::kAnyReceiver,
             /*only_first_allowed=*/true) != std::nullopt;
}

bool IsDataViewGetterSig(const wasm::CanonicalSig* sig,
                         wasm::CanonicalValueType return_type) {
  return sig->parameter_count() == 3 && sig->return_count() == 1 &&
         sig->GetParam(0) == wasm::kWasmExternRef &&
         sig->GetParam(1) == wasm::kWasmI32 &&
         sig->GetParam(2) == wasm::kWasmI32 && sig->GetReturn(0) == return_type;
}

bool IsDataViewSetterSig(const wasm::CanonicalSig* sig,
                         wasm::CanonicalValueType value_type) {
  return sig->parameter_count() == 4 && sig->return_count() == 0 &&
         sig->GetParam(0) == wasm::kWasmExternRef &&
         sig->GetParam(1) == wasm::kWasmI32 && sig->GetParam(2) == value_type &&
         sig->GetParam(3) == wasm::kWasmI32;
}

const MachineSignature* GetFunctionSigForFastApiImport(
    WasmModuleSignatureStorage* storage, const CFunctionInfo* info) {
  uint32_t arg_count = info->ArgumentCount();
  uint32_t ret_count =
      info->ReturnInfo().GetType() == CTypeInfo::Type::kVoid ? 0 : 1;
  constexpr uint32_t param_offset = 1;

  MachineSignature::Builder sig_builder(storage, ret_count,
                                        arg_count - param_offset);
  if (ret_count) {
    sig_builder.AddReturn(MachineType::TypeForCType(info->ReturnInfo()));
  }

  for (uint32_t i = param_offset; i < arg_count; ++i) {
    sig_builder.AddParam(MachineType::TypeForCType(info->ArgumentInfo(i)));
  }
  return sig_builder.Get();
}

// This detects imports of the forms:
// - `Function.prototype.call.bind(foo)`, where `foo` is something that has a
//   Builtin id.
// - JSFunction with Builtin id (e.g. `parseFloat`, `Math.sin`).
WellKnownImport CheckForWellKnownImport(
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data, int func_index,
    DirectHandle<JSReceiver> callable, const wasm::CanonicalSig* sig) {
  WellKnownImport kGeneric = WellKnownImport::kGeneric;  // "using" is C++20.
  if (trusted_instance_data.is_null()) return kGeneric;
  // Check for plain JS functions.
  if (IsJSFunction(*callable)) {
    Tagged<JSFunction> func = Cast<JSFunction>(*callable);
    if (func->native_context() != trusted_instance_data->native_context()) {
      // Inlined well-known imports execute and throw errors in the Wasm
      // instance's native context, so do not inline functions from other
      // realms.
      return kGeneric;
    }
    Tagged<SharedFunctionInfo> sfi = func->shared();
    if (!sfi->HasBuiltinId()) return kGeneric;
    // This needs to be a separate switch because it allows other cases than
    // the one below. Merging them would be invalid, because we would then
    // recognize receiver-requiring methods even when they're (erroneously)
    // being imported such that they don't get a receiver.
    switch (sfi->builtin_id()) {
        // =================================================================
        // String-related imports that aren't part of the JS String Builtins
        // proposal.
      case Builtin::kNumberParseFloat:
        if (sig->parameter_count() == 1 && sig->return_count() == 1 &&
            IsStringRef(sig->GetParam(0)) &&
            sig->GetReturn(0) == wasm::kWasmF64) {
          return WellKnownImport::kParseFloat;
        }
        break;

        // =================================================================
        // Math functions.
#define COMPARE_MATH_BUILTIN_F64(name, sig_name)             \
  case Builtin::kMath##name: {                               \
    if (!v8_flags.wasm_math_intrinsics) return kGeneric;     \
    const FunctionSig* builtin_sig = &impl::kSig_##sig_name; \
    DCHECK_NOT_NULL(builtin_sig);                            \
    if (EquivalentNumericSig(sig, builtin_sig)) {            \
      return WellKnownImport::kMathF64##name;                \
    }                                                        \
    break;                                                   \
  }

        COMPARE_MATH_BUILTIN_F64(Acos, d_d)
        COMPARE_MATH_BUILTIN_F64(Asin, d_d)
        COMPARE_MATH_BUILTIN_F64(Atan, d_d)
        COMPARE_MATH_BUILTIN_F64(Atan2, d_dd)
        COMPARE_MATH_BUILTIN_F64(Cos, d_d)
        COMPARE_MATH_BUILTIN_F64(Sin, d_d)
        COMPARE_MATH_BUILTIN_F64(Tan, d_d)
        COMPARE_MATH_BUILTIN_F64(Exp, d_d)
        COMPARE_MATH_BUILTIN_F64(Log, d_d)
        COMPARE_MATH_BUILTIN_F64(Pow, d_dd)
        COMPARE_MATH_BUILTIN_F64(Sqrt, d_d)

#undef COMPARE_MATH_BUILTIN_F64

      default:
        break;
    }
    return kGeneric;
  }

  // Check for bound JS functions.
  // First part: check that the callable is a bound function whose target
  // is {Function.prototype.call}, and which only binds a receiver.
  if (!IsJSBoundFunction(*callable)) return kGeneric;
  auto bound = Cast<JSBoundFunction>(callable);
  if (bound->bound_arguments()->length().value() != 0) return kGeneric;
  if (!IsJSFunction(bound->bound_target_function())) return kGeneric;
  Tagged<SharedFunctionInfo> sfi =
      Cast<JSFunction>(bound->bound_target_function())->shared();
  if (!sfi->HasBuiltinId()) return kGeneric;
  if (sfi->builtin_id() != Builtin::kFunctionPrototypeCall) return kGeneric;
  // Second part: check if the bound receiver is one of the builtins for which
  // we have special-cased support.
  Tagged<Object> bound_this = bound->bound_this();
  if (!IsJSFunction(bound_this)) return kGeneric;
  Tagged<JSFunction> bound_this_func = Cast<JSFunction>(bound_this);
  if (bound_this_func->native_context() !=
      trusted_instance_data->native_context()) {
    // Inlined well-known imports execute and throw errors in the Wasm
    // instance's native context, so do not inline functions from other realms.
    return kGeneric;
  }
  sfi = bound_this_func->shared();
  Isolate* isolate = Isolate::Current();
  if (v8_flags.wasm_fast_api && sfi->IsApiFunction()) {
    Tagged<FunctionTemplateInfo> api_func_data = sfi->api_func_data();
    std::optional<CFunctionWithSignature> c_function =
        FindSupportedWasmFastApiFunction(isolate, sig, sfi, api_func_data,
                                         ReceiverKind::kFirstParamIsReceiver,
                                         /*only_first_allowed=*/false);
    if (c_function) {
      NativeModule* native_module = trusted_instance_data->native_module();
      if (!native_module->TrySetFastApiCallTarget(func_index,
                                                  c_function->address)) {
        return kGeneric;
      }
#ifdef V8_USE_SIMULATOR_WITH_GENERIC_C_CALLS
      Address c_functions[] = {c_function->address};
      const v8::CFunctionInfo* const c_signatures[] = {c_function->signature};
      isolate->simulator_data()->RegisterFunctionsAndSignatures(
          c_functions, c_signatures, 1);
#endif  //  V8_USE_SIMULATOR_WITH_GENERIC_C_CALLS
      // Store the signature of the C++ function in the native_module. We check
      // first if the signature already exists in the native_module such that we
      // do not create a copy of the signature unnecessarily. Since
      // `has_fast_api_signature` and `set_fast_api_signature` don't happen
      // atomically, it is still possible that multiple copies of the signature
      // get created. However, the `TrySetFastApiCallTarget` above guarantees
      // that if there are concurrent calls to `set_cast_api_signature`, then
      // all calls would store the same signature to the native module.
      if (!native_module->has_fast_api_signature(func_index)) {
        base::MutexGuard lock{
            &native_module->module()->signature_storage_mutex};
        native_module->set_fast_api_signature(
            func_index, GetFunctionSigForFastApiImport(
                            &native_module->module()->signature_storage,
                            c_function->signature));
      }

      DirectHandle<HeapObject> js_signature(api_func_data->signature(),
                                            isolate);
      DirectHandle<Object> callback_data(
          api_func_data->callback_data(kAcquireLoad), isolate);
      DirectHandle<WasmFastApiCallData> fast_api_call_data =
          isolate->factory()->NewWasmFastApiCallData(js_signature,
                                                     callback_data);
      trusted_instance_data->well_known_imports()->set(func_index,
                                                       *fast_api_call_data);
      return WellKnownImport::kFastAPICall;
    }
  }
  if (!sfi->HasBuiltinId()) return kGeneric;
  switch (sfi->builtin_id()) {
#if V8_INTL_SUPPORT
    case Builtin::kStringPrototypeToLocaleLowerCase:
      if (sig->parameter_count() == 2 && sig->return_count() == 1 &&
          IsStringRef(sig->GetParam(0)) && IsStringRef(sig->GetParam(1)) &&
          IsStringRef(sig->GetReturn(0))) {
        DCHECK_GE(func_index, 0);
        trusted_instance_data->well_known_imports()->set(func_index,
                                                         bound_this);
        return WellKnownImport::kStringToLocaleLowerCaseStringref;
      }
      break;
    case Builtin::kStringPrototypeToLowerCaseIntl:
      if (sig->parameter_count() == 1 && sig->return_count() == 1 &&
          IsStringRef(sig->GetParam(0)) && IsStringRef(sig->GetReturn(0))) {
        return WellKnownImport::kStringToLowerCaseStringref;
      } else if (sig->parameter_count() == 1 && sig->return_count() == 1 &&
                 sig->GetParam(0) == wasm::kWasmExternRef &&
                 sig->GetReturn(0) == wasm::kWasmExternRef) {
        return WellKnownImport::kStringToLowerCaseImported;
      }
      break;
#endif
    case Builtin::kDataViewPrototypeGetBigInt64:
      if (IsDataViewGetterSig(sig, wasm::kWasmI64)) {
        return WellKnownImport::kDataViewGetBigInt64;
      }
      break;
    case Builtin::kDataViewPrototypeGetBigUint64:
      if (IsDataViewGetterSig(sig, wasm::kWasmI64)) {
        return WellKnownImport::kDataViewGetBigUint64;
      }
      break;
    case Builtin::kDataViewPrototypeGetFloat32:
      if (IsDataViewGetterSig(sig, wasm::kWasmF32)) {
        return WellKnownImport::kDataViewGetFloat32;
      }
      break;
    case Builtin::kDataViewPrototypeGetFloat64:
      if (IsDataViewGetterSig(sig, wasm::kWasmF64)) {
        return WellKnownImport::kDataViewGetFloat64;
      }
      break;
    case Builtin::kDataViewPrototypeGetInt8:
      if (sig->parameter_count() == 2 && sig->return_count() == 1 &&
          sig->GetParam(0) == wasm::kWasmExternRef &&
          sig->GetParam(1) == wasm::kWasmI32 &&
          sig->GetReturn(0) == wasm::kWasmI32) {
        return WellKnownImport::kDataViewGetInt8;
      }
      break;
    case Builtin::kDataViewPrototypeGetInt16:
      if (IsDataViewGetterSig(sig, wasm::kWasmI32)) {
        return WellKnownImport::kDataViewGetInt16;
      }
      break;
    case Builtin::kDataViewPrototypeGetInt32:
      if (IsDataViewGetterSig(sig, wasm::kWasmI32)) {
        return WellKnownImport::kDataViewGetInt32;
      }
      break;
    case Builtin::kDataViewPrototypeGetUint8:
      if (sig->parameter_count() == 2 && sig->return_count() == 1 &&
          sig->GetParam(0) == wasm::kWasmExternRef &&
          sig->GetParam(1) == wasm::kWasmI32 &&
          sig->GetReturn(0) == wasm::kWasmI32) {
        return WellKnownImport::kDataViewGetUint8;
      }
      break;
    case Builtin::kDataViewPrototypeGetUint16:
      if (IsDataViewGetterSig(sig, wasm::kWasmI32)) {
        return WellKnownImport::kDataViewGetUint16;
      }
      break;
    case Builtin::kDataViewPrototypeGetUint32:
      if (IsDataViewGetterSig(sig, wasm::kWasmI32)) {
        return WellKnownImport::kDataViewGetUint32;
      }
      break;

    case Builtin::kDataViewPrototypeSetBigInt64:
      if (IsDataViewSetterSig(sig, wasm::kWasmI64)) {
        return WellKnownImport::kDataViewSetBigInt64;
      }
      break;
    case Builtin::kDataViewPrototypeSetBigUint64:
      if (IsDataViewSetterSig(sig, wasm::kWasmI64)) {
        return WellKnownImport::kDataViewSetBigUint64;
      }
      break;
    case Builtin::kDataViewPrototypeSetFloat32:
      if (IsDataViewSetterSig(sig, wasm::kWasmF32)) {
        return WellKnownImport::kDataViewSetFloat32;
      }
      break;
    case Builtin::kDataViewPrototypeSetFloat64:
      if (IsDataViewSetterSig(sig, wasm::kWasmF64)) {
        return WellKnownImport::kDataViewSetFloat64;
      }
      break;
    case Builtin::kDataViewPrototypeSetInt8:
      if (sig->parameter_count() == 3 && sig->return_count() == 0 &&
          sig->GetParam(0) == wasm::kWasmExternRef &&
          sig->GetParam(1) == wasm::kWasmI32 &&
          sig->GetParam(2) == wasm::kWasmI32) {
        return WellKnownImport::kDataViewSetInt8;
      }
      break;
    case Builtin::kDataViewPrototypeSetInt16:
      if (IsDataViewSetterSig(sig, wasm::kWasmI32)) {
        return WellKnownImport::kDataViewSetInt16;
      }
      break;
    case Builtin::kDataViewPrototypeSetInt32:
      if (IsDataViewSetterSig(sig, wasm::kWasmI32)) {
        return WellKnownImport::kDataViewSetInt32;
      }
      break;
    case Builtin::kDataViewPrototypeSetUint8:
      if (sig->parameter_count() == 3 && sig->return_count() == 0 &&
          sig->GetParam(0) == wasm::kWasmExternRef &&
          sig->GetParam(1) == wasm::kWasmI32 &&
          sig->GetParam(2) == wasm::kWasmI32) {
        return WellKnownImport::kDataViewSetUint8;
      }
      break;
    case Builtin::kDataViewPrototypeSetUint16:
      if (IsDataViewSetterSig(sig, wasm::kWasmI32)) {
        return WellKnownImport::kDataViewSetUint16;
      }
      break;
    case Builtin::kDataViewPrototypeSetUint32:
      if (IsDataViewSetterSig(sig, wasm::kWasmI32)) {
        return WellKnownImport::kDataViewSetUint32;
      }
      break;
    case Builtin::kDataViewPrototypeGetByteLength:
      if (sig->parameter_count() == 1 && sig->return_count() == 1 &&
          sig->GetParam(0) == wasm::kWasmExternRef &&
          sig->GetReturn(0) == kWasmF64) {
        return WellKnownImport::kDataViewByteLength;
      }
      break;
    case Builtin::kNumberPrototypeToString:
      if (sig->parameter_count() == 2 && sig->return_count() == 1 &&
          sig->GetParam(0) == wasm::kWasmI32 &&
          sig->GetParam(1) == wasm::kWasmI32 &&
          IsStringOrExternRef(sig->GetReturn(0))) {
        return WellKnownImport::kIntToString;
      }
      if (sig->parameter_count() == 1 && sig->return_count() == 1 &&
          sig->GetParam(0) == wasm::kWasmF64 &&
          IsStringOrExternRef(sig->GetReturn(0))) {
        return WellKnownImport::kDoubleToString;
      }
      break;
    case Builtin::kStringPrototypeIndexOf:
      // (string, string, i32) -> (i32).
      if (sig->parameter_count() == 3 && sig->return_count() == 1 &&
          IsStringRef(sig->GetParam(0)) && IsStringRef(sig->GetParam(1)) &&
          sig->GetParam(2) == wasm::kWasmI32 &&
          sig->GetReturn(0) == wasm::kWasmI32) {
        return WellKnownImport::kStringIndexOf;
      } else if (sig->parameter_count() == 3 && sig->return_count() == 1 &&
                 sig->GetParam(0) == wasm::kWasmExternRef &&
                 sig->GetParam(1) == wasm::kWasmExternRef &&
                 sig->GetParam(2) == wasm::kWasmI32 &&
                 sig->GetReturn(0) == wasm::kWasmI32) {
        return WellKnownImport::kStringIndexOfImported;
      }
      break;
    default:
      break;
  }
  return kGeneric;
}

}  // namespace

ResolvedWasmImport::ResolvedWasmImport(
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data, int func_index,
    DirectHandle<JSReceiver> callable, wasm::CanonicalValueType expected_type,
    const wasm::CanonicalSig* expected_sig, WellKnownImport preknown_import)
    : expected_arity_(static_cast<uint16_t>(expected_sig->parameter_count())) {
  static_assert(wasm::kV8MaxWasmFunctionParams <= kMaxUInt16);
  SetCallable(Isolate::Current(), callable);
  kind_ = ComputeKind(trusted_instance_data, func_index, expected_type,
                      expected_sig, preknown_import);
  DCHECK_IMPLIES(!IsJSFunctionKind(kind_),
                 expected_arity_ == expected_sig->parameter_count());
  // When the import is a WasmSuspendingObject, the inner callable should be a
  // JS callable, which is checked by the constructor. But it can be corrupted
  // later and replaced with a wasm function. This leads to an invalid state
  // where we 1) have an import of kind kWasmToWasm but 2) we did not cache the
  // original WasmFuncRef in the instance. This breaks the logic of
  // {GetOrCreateFuncRef} and we end up with a function signature confusion if
  // we try to re-export that function.
  // This should also be caught by an SBXCHECK in {GetOrCreateFuncRef} which
  // protects against a more general version of this issue.
  CHECK(!(suspend_ == kSuspend &&
          (kind_ == ImportCallKind::kWasmToWasm ||
           kind_ == ImportCallKind::kReexportedJSFunction)));
}

void ResolvedWasmImport::SetCallable(Isolate* isolate,
                                     Tagged<JSReceiver> callable) {
  SetCallable(isolate, direct_handle(callable, isolate));
}
void ResolvedWasmImport::SetCallable(Isolate* isolate,
                                     DirectHandle<JSReceiver> callable) {
  callable_ = callable;
  trusted_function_data_ = {};
  if (!IsJSFunction(*callable)) return;
  Tagged<SharedFunctionInfo> sfi = Cast<JSFunction>(*callable_)->shared();
  Tagged<WasmFunctionData> function_data;
  if (TryCast(sfi->GetTrustedData(isolate), &function_data)) {
    if (Tagged<WasmExportedFunctionData> exported_data;
        TryCast(function_data, &exported_data) &&
        exported_data->is_promising()) {
      // `WebAssembly.promising()` wrappers are plain JS functions, not Wasm
      // exported functions.
      return;
    }
    trusted_function_data_ = direct_handle(function_data, isolate);
  }
}

ImportCallKind ResolvedWasmImport::ComputeKind(
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data, int func_index,
    wasm::CanonicalValueType expected_type,
    const wasm::CanonicalSig* expected_sig, WellKnownImport preknown_import) {
  // If we already have a compile-time import, simply pass that through.
  if (IsCompileTimeImport(preknown_import)) {
    well_known_status_ = preknown_import;
    DCHECK(IsJSFunction(*callable_));
#ifdef DEBUG
    Tagged<SharedFunctionInfo> shared = Cast<JSFunction>(*callable_)->shared();
    // Tier-up re-resolves without {preknown_import} and must reach the same
    // arity and kind below.
    DCHECK_EQ(shared->internal_formal_parameter_count_without_receiver(),
              expected_sig->parameter_count());
    DCHECK(is_strict(shared->language_mode()) || shared->native());
#endif
    if (preknown_import == WellKnownImport::kConfigureAllPrototypes) {
      // Note: this relies on no other WKI storing the same Smi in the
      // FixedArray. If that ever becomes a problem, we could switch to some
      // unique symbol (in read-only space). As of this writing, there are only
      // two other users of this array, and they both store HeapObjects.
      trusted_instance_data->well_known_imports()->set(
          func_index, Smi::FromInt(static_cast<int>(
                          WellKnownImport::kConfigureAllPrototypes)));
    }
    return ImportCallKind::kJSFunctionUndefinedReceiver;
  }
  Isolate* isolate = Isolate::Current();
  // {isolate->raw_native_context()} is the importing realm (entered by both
  // instantiation and Runtime_TierUpWasmToJSWrapper).
  DCHECK(!isolate->context().is_null());
  DCHECK_IMPLIES(
      !trusted_instance_data.is_null(),
      trusted_instance_data->native_context() == isolate->raw_native_context());
  if (IsWasmSuspendingObject(*callable_)) {
    suspend_ = kSuspend;
    callable_ =
        handle(Cast<WasmSuspendingObject>(*callable_)->callable(), isolate);
  }
  if (!trusted_function_data_.is_null()) {
    if (Tagged<WasmExportedFunctionData> data;
        TryCast(*trusted_function_data_, &data)) {
      DCHECK(!data->is_promising());
      if (!wasm::GetTypeCanonicalizer()->IsCanonicalSubtype(
              data->internal()->sig()->index(), expected_type)) {
        return ImportCallKind::kLinkError;
      }
      uint32_t function_index = static_cast<uint32_t>(data->function_index());
      if (function_index >=
          data->instance_data()->module()->num_imported_functions) {
        return ImportCallKind::kWasmToWasm;
      }
      ImportedFunctionEntry entry(direct_handle(data->instance_data(), isolate),
                                  function_index);
      Tagged<WasmImportData> import_data =
          TrustedCast<WasmImportData>(entry.implicit_arg());
      if (data->internal()->sig() != expected_sig ||
          import_data->native_context() != isolate->raw_native_context()) {
        if (!v8_flags.wasm_jitless) {
          return ImportCallKind::kReexportedJSFunction;
        }
        // In jitless mode, fall through without unwrapping so direct
        // JS-compatible calls invoke the exported function's JS-to-Wasm
        // interpreter wrapper, preserving its signature checks.
      } else {
        // Resolve the shortcut to the underlying callable and continue.
        suspend_ = import_data->suspend();
        SetCallable(isolate, entry.callable());
      }
    }
  }
  if (WasmCapiFunction::IsWasmCapiFunction(*callable_)) {
    // TODO(jkummerow): Update this to follow the style of the other kinds of
    // functions.
    auto capi_function = Cast<WasmCapiFunction>(callable_);
    if (!capi_function->MatchesSignature(expected_sig->index())) {
      return ImportCallKind::kLinkError;
    }
    return ImportCallKind::kWasmToCapi;
  }
  // Assuming we are calling to JS, check whether this would be a runtime error.
  if (!wasm::IsJSCompatibleSignature(expected_sig)) {
    return ImportCallKind::kRuntimeTypeError;
  }
  // Check if this can be a JS fast API call.
  if (v8_flags.turbo_fast_api_calls &&
      ResolveBoundJSFastApiFunction(expected_sig, callable_)) {
    return ImportCallKind::kWasmToJSFastApi;
  }
  well_known_status_ = CheckForWellKnownImport(
      trusted_instance_data, func_index, callable_, expected_sig);
  if (well_known_status_ == WellKnownImport::kLinkError) {
    return ImportCallKind::kLinkError;
  }
  // TODO(jkummerow): It would be nice to return a JSFunction kind here
  // whenever {well_known_status_ != kGeneric}, so that the generic wrapper
  // can be used instead of a compiled wrapper; but that requires adding
  // support for calling bound functions to the generic wrapper first.

  if (IsJSFunction(*callable_)) {
    auto function = Cast<JSFunction>(callable_);
    DirectHandle<SharedFunctionInfo> shared(function->shared(), isolate);

    if (IsClassConstructor(shared->kind())) {
      // Class constructor will throw anyway.
      return ImportCallKind::kUseCallBuiltin;
    }

    expected_arity_ =
        shared->internal_formal_parameter_count_without_receiver();

    if (is_strict(shared->language_mode()) || shared->native()) {
      return ImportCallKind::kJSFunctionUndefinedReceiver;
    }
    if (function->native_context() == isolate->raw_native_context()) {
      return ImportCallKind::kJSFunctionSameRealmReceiver;
    }
    return ImportCallKind::kJSFunctionCrossRealmReceiver;
  }
  // Unknown case. Use the call builtin.
  return ImportCallKind::kUseCallBuiltin;
}

// A helper class to simplify instantiating a module from a module object.
// It closes over the {Isolate}, the {ErrorThrower}, etc.
class InstanceBuilder {
 public:
  InstanceBuilder(Isolate* isolate, v8::metrics::Recorder::ContextId context_id,
                  ErrorThrower* thrower,
                  DirectHandle<WasmModuleObject> module_object,
                  MaybeDirectHandle<JSReceiver> ffi,
                  MaybeDirectHandle<Map> maybe_instance_map);

  // Build an instance, in all of its glory.
  MaybeDirectHandle<WasmInstanceObject> Build();
  // Run the start function, if any.
  bool ExecuteStartFunction();

 private:
  Isolate* isolate_;
  v8::metrics::Recorder::ContextId context_id_;
  const std::shared_ptr<NativeModule> native_module_;
  const base::Vector<const uint8_t> wire_bytes_;
  const WasmEnabledFeatures enabled_;
  const WasmModule* const module_;
  ErrorThrower* thrower_;
  DirectHandle<WasmModuleObject> untrusted_module_object_;
  DirectHandle<WasmTrustedInstanceData> trusted_data_;
  MaybeDirectHandle<JSReceiver> ffi_;
  MaybeDirectHandle<Map> maybe_instance_map_;
  DirectHandle<ByteArray> untagged_globals_;
  DirectHandle<FixedArray> tagged_globals_;
  DirectHandleVector<WasmTagObject> tags_wrappers_;
  DirectHandle<JSFunction> start_function_;
  DirectHandleVector<Object> sanitized_imports_;
  std::vector<WellKnownImport> well_known_imports_;
  // We pass this {Zone} to the temporary {WasmFullDecoder} we allocate during
  // each call to {EvaluateConstantExpression}, and reset it after each such
  // call. This has been found to improve performance a bit over allocating a
  // new {Zone} each time.
  Zone init_expr_zone_;

  std::string ImportName(uint32_t index) {
    const WasmImport& import = module_->import_table[index];
    const char* wire_bytes_start =
        reinterpret_cast<const char*>(wire_bytes_.data());
    std::ostringstream oss;
    oss << "Import #" << index << " \"";
    oss.write(wire_bytes_start + import.module_name.offset(),
              import.module_name.length());
    oss << "\" \"";
    oss.write(wire_bytes_start + import.field_name.offset(),
              import.field_name.length());
    oss << "\"";
    return oss.str();
  }

  std::string ImportName(uint32_t index, DirectHandle<String> module_name) {
    std::ostringstream oss;
    oss << "Import #" << index << " \"" << module_name->ToCString().get()
        << "\"";
    return oss.str();
  }

  // Look up an import value in the {ffi_} object.
  MaybeDirectHandle<Object> LookupImport(uint32_t index,
                                         DirectHandle<String> module_name,
                                         DirectHandle<String> import_name);

  // Load data segments into the memory.
  void LoadDataSegments();

  void WriteGlobalValue(const WasmGlobal& global, const WasmValue& value);

  void SanitizeImports();

  // Creation of a Wasm instance with {Build()} is split into several phases:
  //
  // First phase: initializes (trusted) objects, so if it fails halfway
  // through (when validation errors are encountered), it must not leave
  // pointers to half-initialized objects elsewhere in memory (e.g. it
  // must not register the instance in "uses" lists, nor write active
  // element segments into imported tables).
  Maybe<bool> Build_Phase1(const DisallowJavascriptExecution& no_js);
  // The last part of the first phase finalizes initialization of trusted
  // objects and creates pointers from elsewhere to them. This sub-phase
  // can never fail, but should still happen under the lifetime of the
  // TrustedPointerPublishingScope.
  // When reaching the end of this phase, all created objects (for the
  // instance, tables, globals, etc) must be in fully initialized and
  // self-consistent state, ready to execute user code (such as the "start"
  // function, or fallible user-provided initializers).
  void Build_Phase1_Infallible();
  // Second phase: runs module-provided initializers and as such can fail,
  // but may assume that just-created objects have been initialized to a
  // consistent state, and *must* assume that these objects are already
  // reachable from elsewhere (so must no longer be made inaccessible on
  // failure).
  Maybe<bool> Build_Phase2();

  // Allocate the memory.
  MaybeDirectHandle<WasmMemoryObject> AllocateMemory(uint32_t memory_index);

  // Processes a single imported function.
  bool ProcessImportedFunction(int import_index, DirectHandle<Object> value,
                               WellKnownImport preknown_import);

  // Process a single imported table.
  bool ProcessImportedTable(int import_index, int table_index,
                            DirectHandle<Object> value);

  // Process a single imported global.
  bool ProcessImportedGlobal(int import_index, int global_index,
                             DirectHandle<Object> value);

  // Process a single imported WasmGlobalObject.
  bool ProcessImportedWasmGlobalObject(
      int import_index, const WasmGlobal& global,
      DirectHandle<WasmGlobalObject> global_object);

  // Process the imports, including functions, tables, and globals, in
  // order, loading them from the {ffi_} object. Returns true on success.
  bool ProcessImports();

  // Process all imported memories, placing the WasmMemoryObjects in the
  // supplied {FixedArray}.
  bool ProcessImportedMemories(
      DirectHandle<FixedArray> imported_memory_objects);

  template <typename T>
  T* GetRawUntaggedGlobalPtr(const WasmGlobal& global);

  // Process initialization of globals.
  void InitGlobals();

  // Process the exports, creating wrappers for functions, tables, memories,
  // and globals.
  void ProcessExports();

  void SetTableInitialValues();

  void LoadTableSegments();

  // Creates new tags. Note that some tags might already exist if they were
  // imported, those tags will be reused.
  void InitializeTags();
};

namespace {
class WriteOutPGOTask : public v8::Task {
 public:
  explicit WriteOutPGOTask(std::weak_ptr<NativeModule> native_module)
      : native_module_(std::move(native_module)) {}

  void Run() final {
    std::shared_ptr<NativeModule> native_module = native_module_.lock();
    if (!native_module) return;
    DumpProfileToFile(native_module->module(), native_module->wire_bytes(),
                      native_module->tiering_budget_array());
    Schedule(std::move(native_module_));
  }

  static void Schedule(std::weak_ptr<NativeModule> native_module) {
    // Write out PGO info every 10 seconds.
    V8::GetCurrentPlatform()->PostDelayedTaskOnWorkerThread(
        TaskPriority::kUserVisible,
        std::make_unique<WriteOutPGOTask>(std::move(native_module)), 10.0);
  }

 private:
  const std::weak_ptr<NativeModule> native_module_;
};

}  // namespace

MaybeDirectHandle<WasmInstanceObject> InstantiateToInstanceObject(
    Isolate* isolate, ErrorThrower* thrower,
    DirectHandle<WasmModuleObject> module_object,
    MaybeDirectHandle<JSReceiver> imports,
    MaybeDirectHandle<Map> maybe_instance_map) {
  v8::metrics::Recorder::ContextId context_id =
      isolate->GetOrRegisterRecorderContextId(isolate->native_context());
  InstanceBuilder builder(isolate, context_id, thrower, module_object, imports,
                          maybe_instance_map);
  MaybeDirectHandle<WasmInstanceObject> instance_object = builder.Build();
  if (!instance_object.is_null()) {
    CppGCManaged<NativeModule>::Ptr native_module =
        module_object->native_module();
    if (v8_flags.wasm_pgo_to_file && native_module->ShouldPgoDataBeWritten() &&
        native_module->module()->num_defined_functions > 0) {
      WriteOutPGOTask::Schedule(std::move(native_module).as_shared_ptr());
    }
    if (builder.ExecuteStartFunction()) {
      return instance_object;
    }
  }
  DCHECK(isolate->has_exception() || thrower->error());
  return {};
}

InstanceBuilder::InstanceBuilder(Isolate* isolate,
                                 v8::metrics::Recorder::ContextId context_id,
                                 ErrorThrower* thrower,
                                 DirectHandle<WasmModuleObject> module_object,
                                 MaybeDirectHandle<JSReceiver> ffi,
                                 MaybeDirectHandle<Map> maybe_instance_map)
    : isolate_(isolate),
      context_id_(context_id),
      native_module_(module_object->native_module().as_shared_ptr()),
      wire_bytes_(native_module_->wire_bytes()),
      enabled_(native_module_->enabled_features()),
      module_(native_module_->module()),
      thrower_(thrower),
      untrusted_module_object_(module_object),
      ffi_(ffi),
      maybe_instance_map_(maybe_instance_map),
      tags_wrappers_(isolate),
      sanitized_imports_(isolate),
      init_expr_zone_(isolate_->allocator(), "constant expression zone") {
  sanitized_imports_.reserve(module_->import_table.size());
  well_known_imports_.reserve(module_->num_imported_functions);
}

// Build an instance, in all of its glory.
MaybeDirectHandle<WasmInstanceObject> InstanceBuilder::Build() {
  TRACE_EVENT(TRACE_DISABLED_BY_DEFAULT("v8.wasm.detailed"),
              "wasm.InstanceBuilder.Build");
  // Will check whether {ffi_} is available.
  SanitizeImports();
  if (thrower_->error()) return {};

  // From here on, we expect the build pipeline to run without exiting to JS.
  DisallowJavascriptExecution no_js(isolate_);
  // Remember the start of instantiation, if we have a high resolution timer.
  base::TimeTicks start;
  if (base::TimeTicks::IsHighResolution()) start = base::TimeTicks::Now();

  // Phase 1: uses a {TrustedPointerPublishingScope} to make the new,
  // partially-initialized instance inaccessible in case of failure.
  if (Build_Phase1(no_js).IsNothing()) return {};
  // Phase 2: assumes that the new instance is already sufficiently
  // consistently initialized to be exposed to user code.
  if (Build_Phase2().IsNothing()) return {};

  v8::metrics::WasmModuleInstantiated module_instantiated{
      .async = false,
      .success = true,
      .imported_function_count = module_->num_imported_functions};
  if (!start.IsNull()) {
    base::TimeDelta duration = base::TimeTicks::Now() - start;
    module_instantiated.wall_clock_duration_in_us = duration.InMicroseconds();
    isolate_->counters()->wasm_instantiate_wasm_module_time()->AddTimedSample(
        duration);
  }

  isolate_->metrics_recorder()->DelayMainThreadEvent(module_instantiated,
                                                     context_id_);

  // Publish any delayed counter updates.
  native_module_->counter_updates()->Publish(isolate_);
  GetWasmImportWrapperCache()->PublishCounterUpdates(isolate_);
  GetWasmStackEntryWrapperCache()->PublishCounterUpdates(isolate_);

  return direct_handle(trusted_data_->instance_object(), isolate_);
}

Maybe<bool> InstanceBuilder::Build_Phase1(
    const DisallowJavascriptExecution& no_js) {
  // Any trusted pointers created here will be zapped unless instantiation
  // successfully runs to completion, to prevent trusted objects that violate
  // their own internal invariants because they're only partially-initialized
  // from becoming accessible to untrusted code.
  // We assume failure for now, and will update to success later.
  TrustedPointerPublishingScope publish_trusted_objects(isolate_, no_js);
  publish_trusted_objects.MarkFailure();

  //--------------------------------------------------------------------------
  // Create the WebAssembly.Instance object.
  //--------------------------------------------------------------------------
  TRACE("New module instantiation for %p\n", native_module_.get());
  trusted_data_ = WasmTrustedInstanceData::New(
      isolate_, untrusted_module_object_, native_module_, maybe_instance_map_);

  //--------------------------------------------------------------------------
  // Set up the memory buffers and memory objects and attach them to the
  // instance.
  //--------------------------------------------------------------------------
  DirectHandle<FixedArray> memory_objects{trusted_data_->memory_objects(),
                                          isolate_};
  // First process all imported memories, then allocate non-imported ones.
  if (!ProcessImportedMemories(memory_objects)) return {};
  static_assert(kV8MaxWasmMemories <= kMaxUInt32);
  uint32_t num_memories = static_cast<uint32_t>(module_->memories.size());
  for (uint32_t memory_index = 0; memory_index < num_memories; ++memory_index) {
    if (!IsUndefined(memory_objects->get(memory_index))) continue;
    DirectHandle<WasmMemoryObject> memory_object;
    if (AllocateMemory(memory_index).ToHandle(&memory_object)) {
      memory_objects->set(memory_index, *memory_object);
    } else {
      DCHECK(isolate_->has_exception() || thrower_->error());
      return {};
    }
  }

  //--------------------------------------------------------------------------
  // Set up the globals for the new instance.
  //--------------------------------------------------------------------------
  uint32_t untagged_globals_buffer_size = module_->untagged_globals_buffer_size;
  if (untagged_globals_buffer_size > 0) {
    untagged_globals_ = isolate_->factory()->NewByteArray(
        untagged_globals_buffer_size, AllocationType::kOld);
    std::fill(untagged_globals_->begin(), untagged_globals_->end(), 0);

    trusted_data_->set_untagged_globals_buffer(*untagged_globals_);
  }

  uint32_t tagged_globals_buffer_size = module_->tagged_globals_buffer_size;
  if (tagged_globals_buffer_size > 0) {
    tagged_globals_ = isolate_->factory()->NewFixedArray(
        static_cast<int>(tagged_globals_buffer_size));
    trusted_data_->set_tagged_globals_buffer(*tagged_globals_);
  }

  //--------------------------------------------------------------------------
  // Set up the array of references to imported globals' array buffers.
  //--------------------------------------------------------------------------
  if (module_->num_imported_mutable_globals > 0) {
    // TODO(binji): This allocates one slot for each mutable global, which is
    // more than required if multiple globals are imported from the same
    // module.
    DirectHandle<FixedArray> buffers_array = isolate_->factory()->NewFixedArray(
        module_->num_imported_mutable_globals, AllocationType::kOld);
    trusted_data_->set_imported_mutable_globals_buffers(*buffers_array);
  }

  //--------------------------------------------------------------------------
  // Set up the tag table used for exception tag checks.
  //--------------------------------------------------------------------------
  int tags_count = static_cast<int>(module_->tags.size());
  if (tags_count > 0) {
    DirectHandle<FixedArray> tag_table =
        isolate_->factory()->NewFixedArray(tags_count, AllocationType::kOld);
    trusted_data_->set_tags_table(*tag_table);
    tags_wrappers_.resize(tags_count);
  }

  //--------------------------------------------------------------------------
  // Set up table storage space, and initialize it for non-imported tables.
  //--------------------------------------------------------------------------
  const uint32_t table_count = static_cast<uint32_t>(module_->tables.size());
  if (table_count > 0) {
    DirectHandle<FixedArray> tables =
        isolate_->factory()->NewFixedArray(table_count);
    DirectHandle<ProtectedFixedArray> dispatch_tables =
        isolate_->factory()->NewProtectedFixedArray(table_count);
    trusted_data_->set_tables(*tables);
    trusted_data_->set_dispatch_tables(*dispatch_tables);
    for (uint32_t i = module_->num_imported_tables; i < table_count; i++) {
      const WasmTable& table = module_->tables[i];
      CanonicalValueType canonical_type = module_->canonical_type(table.type);
      // Initialize tables with null for now. We will initialize non-defaultable
      // tables later, in {SetTableInitialValues}.
      DirectHandle<WasmDispatchTable> dispatch_table;
      DirectHandle<WasmTableObject> table_obj = WasmTableObject::New(
          isolate_, trusted_data_, table.type, canonical_type,
          table.initial_size, table.has_maximum_size, table.maximum_size,
          table.type.use_wasm_null()
              ? DirectHandle<HeapObject>{isolate_->factory()->wasm_null()}
              : DirectHandle<HeapObject>{isolate_->factory()->null_value()},
          table.address_type, &dispatch_table);
      tables->set(i, *table_obj);
      dispatch_tables->set(i, *dispatch_table);
      if (i == 0) {
        trusted_data_->set_dispatch_table0(*dispatch_table);
      }
    }
  }

  //--------------------------------------------------------------------------
  // Process the imports for the module.
  //--------------------------------------------------------------------------
  if (!module_->import_table.empty()) {
    if (!ProcessImports()) return {};
  }

  //--------------------------------------------------------------------------
  // Create maps for managed objects (GC proposal).
  // Must happen before {InitGlobals} because globals can refer to these maps.
  //--------------------------------------------------------------------------
  if (!module_->isorecursive_canonical_type_ids.empty()) {
    // Make sure all canonical indices have been set.
    DCHECK(module_->MaxCanonicalTypeIndex().valid());
    TypeCanonicalizer::PrepareForCanonicalTypeId(
        isolate_, module_->MaxCanonicalTypeIndex(),
        SharedFlag{module_->has_shared_part});
  }
  DirectHandle<FixedArray> managed_object_maps =
      isolate_->factory()->NewFixedArray(
          static_cast<int>(module_->types.size()));
  for (uint32_t index = 0; index < module_->types.size(); index++) {
    CreateMapForType(isolate_, module_, ModuleTypeIndex{index},
                     managed_object_maps);
  }
  trusted_data_->set_managed_object_maps(*managed_object_maps);
#if DEBUG
  for (uint32_t i = 0; i < module_->types.size(); i++) {
    Tagged<Object> o = managed_object_maps->get(i);
    DCHECK(IsMap(o));
    Tagged<Map> map = Cast<Map>(o);
    ModuleTypeIndex index{i};
    if (module_->has_signature(index)) {
      DCHECK_EQ(map->instance_type(), WASM_FUNC_REF_TYPE);
    } else if (module_->has_array(index)) {
      DCHECK_EQ(map->instance_type(), WASM_ARRAY_TYPE);
    } else if (module_->has_struct(index)) {
      if (module_->types[i].is_descriptor() &&
          v8_flags.wasm_merged_descriptors) {
        DCHECK_EQ(map->instance_type(), WASM_CUSTOM_MAP_TYPE);
      } else {
        DCHECK_EQ(map->instance_type(), WASM_STRUCT_TYPE);
      }
    }
  }
#endif

  //--------------------------------------------------------------------------
  // Allocate the array that will hold type feedback vectors.
  //--------------------------------------------------------------------------
  if (v8_flags.wasm_inlining) {
    int num_functions = static_cast<int>(module_->num_defined_functions);
    // Zero-fill the array so we can do a quick Smi-check to test if a given
    // slot was initialized.
    DirectHandle<FixedArray> vectors =
        isolate_->factory()->NewFixedArrayWithZeroes(num_functions,
                                                     AllocationType::kOld);
    trusted_data_->set_feedback_vectors(*vectors);
  }

  //--------------------------------------------------------------------------
  // Process the initialization for the module's globals.
  //--------------------------------------------------------------------------
  InitGlobals();
  if (thrower_->error()) return {};

  //--------------------------------------------------------------------------
  // Initialize non-defaultable tables.
  //--------------------------------------------------------------------------
  SetTableInitialValues();
  if (thrower_->error()) return {};

  //--------------------------------------------------------------------------
  // Initialize the tags table.
  //--------------------------------------------------------------------------
  if (tags_count > 0) {
    InitializeTags();
  }

  //--------------------------------------------------------------------------
  // Set up uninitialized element segments.
  //--------------------------------------------------------------------------
  if (!module_->elem_segments.empty()) {
    DirectHandle<FixedArray> elements = isolate_->factory()->NewFixedArray(
        static_cast<int>(module_->elem_segments.size()));
    for (uint32_t i = 0; i < module_->elem_segments.size(); i++) {
      // Initialize declarative segments as empty. The rest remain
      // uninitialized.
      bool is_declarative = module_->elem_segments[i].status ==
                            WasmElemSegment::kStatusDeclarative;
      elements->set(
          i, is_declarative
                 ? Cast<Object>(*isolate_->factory()->empty_fixed_array())
                 : *isolate_->factory()->undefined_value());
    }
    trusted_data_->set_element_segments(*elements);
  }

  //--------------------------------------------------------------------------
  // Create a wrapper for the start function.
  //--------------------------------------------------------------------------
  if (module_->start_function_index >= 0) {
    int start_index = module_->start_function_index;
    auto& function = module_->functions[start_index];

    DCHECK(start_function_.is_null());
    if (function.imported) {
      ImportedFunctionEntry entry(trusted_data_, module_->start_function_index);
      Tagged<Object> callable = entry.maybe_callable();
      if (IsJSFunction(callable)) {
        // If the start function was imported and calls into Blink, we have
        // to pretend that the V8 API was used to enter its correct context.
        // In order to simplify entering the context in {ExecuteStartFunction}
        // below, we just record the callable as the start function.
        start_function_ = direct_handle(Cast<JSFunction>(callable), isolate_);
      }
    }
    if (start_function_.is_null()) {
      // TODO(clemensb): Don't generate an exported function for the start
      // function. Use CWasmEntry instead.
      DirectHandle<WasmFuncRef> func_ref =
          WasmTrustedInstanceData::GetOrCreateFuncRef(
              isolate_, trusted_data_, start_index, kPrecreateExternal);
      DirectHandle<WasmInternalFunction> internal{func_ref->internal(isolate_),
                                                  isolate_};
      start_function_ = WasmInternalFunction::GetOrCreateExternal(internal);
    }
  }

  DCHECK(!isolate_->has_exception());
  TRACE("Successfully built instance for module %p\n", native_module_.get());

#if V8_ENABLE_DRUMBRAKE
  // Skip this event because not (yet) supported by Chromium.

  // v8::metrics::WasmInterpreterJitStatus jit_status;
  // jit_status.jitless = v8_flags.wasm_jitless;
  // isolate_->metrics_recorder()->DelayMainThreadEvent(jit_status,
  // context_id_);
#endif  // V8_ENABLE_DRUMBRAKE

  publish_trusted_objects.MarkSuccess();
  Build_Phase1_Infallible();
  return Just(true);
}

void InstanceBuilder::Build_Phase1_Infallible() {
  //--------------------------------------------------------------------------
  // Register with memories.
  //--------------------------------------------------------------------------
  size_t num_memories = module_->memories.size();
  DirectHandle<FixedArray> memory_objects{trusted_data_->memory_objects(),
                                          isolate_};
  for (uint32_t i = 0; i < num_memories; i++) {
    DirectHandle<WasmMemoryObject> memory{
        Cast<WasmMemoryObject>(memory_objects->get(i)), isolate_};
    WasmMemoryObject::UseInInstance(isolate_, memory, trusted_data_, i);
  }

  //--------------------------------------------------------------------------
  // Register with tables.
  //--------------------------------------------------------------------------
  size_t num_tables = module_->tables.size();
  for (uint32_t i = 0; i < num_tables; i++) {
    Tagged<WasmDispatchTable> dispatch_table;
    if (!TryCast(trusted_data_->dispatch_table(i), &dispatch_table)) {
      continue;  // Not a function table.
    }
    DirectHandle<WasmDispatchTable> dispatch_table_handle{dispatch_table,
                                                          isolate_};
    WasmDispatchTable::AddUse(isolate_, dispatch_table_handle, trusted_data_,
                              i);
  }

  //--------------------------------------------------------------------------
  // Insert the new instance into the script's weak list of instances. This
  // list is used for breakpoints affecting all instances belonging to the
  // script.
  //--------------------------------------------------------------------------
  DCHECK_EQ(untrusted_module_object_->script()->type(), Script::Type::kWasm);
  DirectHandle<WeakArrayList> weak_instance_list(
      untrusted_module_object_->script()->wasm_weak_instance_list(), isolate_);
  DirectHandle<WasmInstanceObject> instance_object(
      trusted_data_->instance_object(), isolate_);
  weak_instance_list =
      WeakArrayList::Append(isolate_, weak_instance_list,
                            MaybeObjectDirectHandle::Weak(instance_object));
  untrusted_module_object_->script()->set_wasm_weak_instance_list(
      *weak_instance_list);
}

Maybe<bool> InstanceBuilder::Build_Phase2() {
  //--------------------------------------------------------------------------
  // Set up the exports object for the new instance.
  //--------------------------------------------------------------------------
  ProcessExports();
  if (thrower_->error()) return {};

  //--------------------------------------------------------------------------
  // Load element segments into tables.
  //--------------------------------------------------------------------------
  if (module_->tables.size() > 0) {
    LoadTableSegments();
    if (thrower_->error()) return {};
  }

  //--------------------------------------------------------------------------
  // Initialize the memory by loading data segments.
  //--------------------------------------------------------------------------
  if (!module_->data_segments.empty()) {
    LoadDataSegments();
    if (thrower_->error()) return {};
  }

  return Just(true);
}

bool InstanceBuilder::ExecuteStartFunction() {
  TRACE_EVENT(TRACE_DISABLED_BY_DEFAULT("v8.wasm.detailed"),
              "wasm.ExecuteStartFunction");
  if (start_function_.is_null()) return true;  // No start function.

  HandleScope scope(isolate_);
  // In case the start function calls out to Blink, we have to make sure that
  // the correct "entered context" is available. This is the equivalent of
  // v8::Context::Enter() and must happen in addition to the function call
  // sequence doing the compiled version of "isolate->set_context(...)".
  HandleScopeImplementer* hsi = isolate_->handle_scope_implementer();
  hsi->EnterContext(start_function_->native_context());

  // Call the JS function.
  DirectHandle<Object> undefined = isolate_->factory()->undefined_value();
  MaybeDirectHandle<Object> retval =
      Execution::Call(isolate_, start_function_, undefined, {});
  hsi->LeaveContext();
  // {start_function_} has to be called only once.
  start_function_ = {};

  if (retval.is_null()) {
    DCHECK(isolate_->has_exception());
    return false;
  }
  return true;
}

// Look up an import value in the {ffi_} object.
MaybeDirectHandle<Object> InstanceBuilder::LookupImport(
    uint32_t index, DirectHandle<String> module_name,
    DirectHandle<String> import_name) {
  // The caller checked that the ffi object is present; and we checked in
  // the JS-API layer that the ffi object, if present, is a JSObject.
  DCHECK(!ffi_.is_null());
  // Look up the module first.
  DirectHandle<Object> module;
  DirectHandle<JSReceiver> module_recv;
  if (!Object::GetPropertyOrElement(isolate_, ffi_.ToHandleChecked(),
                                    module_name)
           .ToHandle(&module) ||
      !TryCast<JSReceiver>(module, &module_recv)) {
    const char* error = module.is_null()
                            ? "module not found"
                            : "module is not an object or function";
    thrower_->TypeError("%s: %s", ImportName(index, module_name).c_str(),
                        error);
    return {};
  }

  MaybeDirectHandle<Object> value =
      Object::GetPropertyOrElement(isolate_, module_recv, import_name);
  if (value.is_null()) {
    thrower_->LinkError("%s: import not found", ImportName(index).c_str());
    return {};
  }

  return value;
}

namespace {
bool MaybeMarkError(ValueOrError value, ErrorThrower* thrower) {
  if (is_error(value)) {
    thrower->RuntimeError("%s",
                          MessageFormatter::TemplateString(to_error(value)));
    return true;
  }
  return false;
}
}  // namespace

// Load data segments into the memory.
void InstanceBuilder::LoadDataSegments() {
  for (const WasmDataSegment& segment : module_->data_segments) {
    uint32_t size = segment.source.length();

    // Passive segments are not copied during instantiation.
    if (!segment.active) continue;

    const WasmMemory& dst_memory = module_->memories[segment.memory_index];
    size_t dest_offset;
    ValueOrError result = EvaluateConstantExpression(
        &init_expr_zone_, segment.dest_addr,
        dst_memory.is_memory64() ? kWasmI64 : kWasmI32, module_, isolate_,
        trusted_data_);
    if (MaybeMarkError(result, thrower_)) return;
    if (dst_memory.is_memory64()) {
      uint64_t dest_offset_64 = to_value(result).to_u64();

      // Clamp to {std::numeric_limits<size_t>::max()}, which is always an
      // invalid offset, so we always fail the bounds check below.
      DCHECK_GT(std::numeric_limits<size_t>::max(), dst_memory.max_memory_size);
      dest_offset = static_cast<size_t>(std::min(
          dest_offset_64, uint64_t{std::numeric_limits<size_t>::max()}));
    } else {
      dest_offset = to_value(result).to_u32();
    }

    size_t memory_size = trusted_data_->memory_size(segment.memory_index);
    if (!base::IsInBounds<size_t>(dest_offset, size, memory_size)) {
      size_t segment_index = &segment - module_->data_segments.data();
      thrower_->RuntimeError(
          "data segment %zu is out of bounds (offset %zu, "
          "length %u, memory size %zu)",
          segment_index, dest_offset, size, memory_size);
      return;
    }

    uint8_t* memory_base = trusted_data_->memory_base(segment.memory_index);
    std::memcpy(memory_base + dest_offset,
                wire_bytes_.begin() + segment.source.offset(), size);
  }
}

void InstanceBuilder::WriteGlobalValue(const WasmGlobal& global,
                                       const WasmValue& value) {
  TRACE("init [globals_start=%p + %u] = %s, type = %s\n",
        reinterpret_cast<uint8_t*>(global.type.is_ref()
                                       ? tagged_globals_->address()
                                       : untagged_globals_->address()),
        global.index_in_buffer, value.to_string().c_str(),
        global.type.name().c_str());
  DCHECK(global.mutability
             ? (value.type() == module_->canonical_type(global.type))
             : IsSubtypeOf(value.type(), module_->canonical_type(global.type)));
  if (global.type.is_numeric()) {
    value.CopyTo(GetRawUntaggedGlobalPtr<uint8_t>(global));
  } else {
    tagged_globals_->set(global.index_in_buffer, *value.to_ref());
  }
}

// Returns the name, Builtin ID, and "length" (in the JSFunction sense, i.e.
// number of parameters) for the function representing the given import.
std::tuple<const char*, Builtin, int> NameBuiltinLength(WellKnownImport wki) {
#define CASE(WKICamelName, BuiltinCamelName, name, length)                \
  case WellKnownImport::k##WKICamelName:                                  \
    return std::make_tuple(name, Builtin::kWebAssembly##BuiltinCamelName, \
                           length)
  switch (wki) {
    CASE(ConfigureAllPrototypes, ConfigureAllPrototypes, "configureAll", 4);
    CASE(StringCast, StringCast, "cast", 1);
    CASE(StringCastShared, StringCast, "cast", 1);
    CASE(StringCharCodeAt, StringCharCodeAt, "charCodeAt", 2);
    CASE(StringCharCodeAtShared, StringCharCodeAt, "charCodeAt", 2);
    CASE(StringCodePointAt, StringCodePointAt, "codePointAt", 2);
    CASE(StringCodePointAtShared, StringCodePointAt, "codePointAt", 2);
    CASE(StringCompare, StringCompare, "compare", 2);
    CASE(StringCompareShared, StringCompare, "compare", 2);
    CASE(StringConcat, StringConcat, "concat", 2);
    CASE(StringConcatShared, StringConcat, "concat", 2);
    CASE(StringEquals, StringEquals, "equals", 2);
    CASE(StringEqualsShared, StringEquals, "equals", 2);
    CASE(StringFromCharCode, StringFromCharCode, "fromCharCode", 1);
    CASE(StringFromCharCodeShared, StringFromCharCodeShared, "fromCharCode", 1);
    CASE(StringFromCodePoint, StringFromCodePoint, "fromCodePoint", 1);
    CASE(StringFromCodePointShared, StringFromCodePointShared, "fromCodePoint",
         1);
    CASE(StringFromUtf8Array, StringFromUtf8Array, "decodeStringFromUTF8Array",
         3);
    CASE(StringFromUtf8ArrayShared, StringFromUtf8ArrayShared,
         "decodeStringFromUTF8Array", 3);
    CASE(StringFromWtf16Array, StringFromWtf16Array, "fromCharCodeArray", 3);
    CASE(StringFromWtf16ArrayShared, StringFromWtf16ArrayShared,
         "fromCharCodeArray", 3);
    CASE(StringIntoUtf8Array, StringIntoUtf8Array, "encodeStringIntoUTF8Array",
         3);
    CASE(StringIntoUtf8ArrayShared, StringIntoUtf8ArrayShared,
         "encodeStringIntoUTF8Array", 3);
    CASE(StringLength, StringLength, "length", 1);
    CASE(StringLengthShared, StringLength, "length", 1);
    CASE(StringMeasureUtf8, StringMeasureUtf8, "measureStringAsUTF8", 1);
    CASE(StringMeasureUtf8Shared, StringMeasureUtf8, "measureStringAsUTF8", 1);
    CASE(StringSubstring, StringSubstring, "substring", 3);
    CASE(StringSubstringShared, StringSubstring, "substring", 3);
    CASE(StringTest, StringTest, "test", 1);
    CASE(StringTestShared, StringTest, "test", 1);
    CASE(StringToUtf8Array, StringToUtf8Array, "encodeStringToUTF8Array", 1);
    CASE(StringToUtf8ArrayShared, StringToUtf8ArrayShared,
         "encodeStringToUTF8Array", 1);
    CASE(StringToWtf16Array, StringToWtf16Array, "intoCharCodeArray", 3);
    CASE(StringToWtf16ArrayShared, StringToWtf16ArrayShared,
         "intoCharCodeArray", 3);
    default:
      UNREACHABLE();  // Only call this for compile-time imports.
  }
#undef CASE
}

DirectHandle<JSFunction> CreateFunctionForCompileTimeImport(
    Isolate* isolate, WellKnownImport wki) {
  auto [name, builtin, length] = NameBuiltinLength(wki);
  Factory* factory = isolate->factory();
  DirectHandle<NativeContext> context(isolate->native_context());
  DirectHandle<Map> map = isolate->function_without_prototype_map();
  DirectHandle<String> name_str = factory->InternalizeUtf8String(name);
  DirectHandle<SharedFunctionInfo> info =
      factory->NewSharedFunctionInfoForBuiltin(name_str, builtin, length,
                                               kAdapt);
  info->set_native(true);
  info->set_language_mode(LanguageMode::kStrict);
  DirectHandle<JSFunction> fun =
      Factory::JSFunctionBuilder{isolate, info, context}.set_map(map).Build();
  return fun;
}

void InstanceBuilder::SanitizeImports() {
  const WellKnownImportsList& well_known_imports =
      module_->type_feedback.well_known_imports;
  const std::string& magic_string_constants =
      native_module_->compile_imports().constants_module();
  const bool has_magic_string_constants =
      native_module_->compile_imports().contains(
          CompileTimeImport::kStringConstants);
  const std::vector<WasmImport>& import_table = module_->import_table;
  sanitized_imports_.resize(import_table.size());

  for (uint32_t index = 0; index < import_table.size(); ++index) {
    if (!sanitized_imports_[index].is_null()) continue;
    const WasmImport& import = import_table[index];

    if (import.kind == kExternalGlobal && has_magic_string_constants &&
        import.module_name.length() == magic_string_constants.size() &&
        std::equal(magic_string_constants.begin(), magic_string_constants.end(),
                   wire_bytes_.begin() + import.module_name.offset())) {
      SharedFlag shared = module_->globals[import.index].type.is_shared();
      DirectHandle<String> value =
          WasmModuleObject::ExtractUtf8StringFromModuleBytes(
              isolate_, wire_bytes_, import.field_name, kNoInternalize, shared);
      sanitized_imports_[index] = value;
      continue;
    }

    if (import.kind == kExternalFunction ||
        import.kind == kExternalExactFunction) {
      WellKnownImport wki = well_known_imports.get(import.index);
      if (IsCompileTimeImport(wki)) {
        DirectHandle<JSFunction> fun =
            CreateFunctionForCompileTimeImport(isolate_, wki);
        sanitized_imports_[index] = fun;
        continue;
      }
    }

    if (ffi_.is_null()) {
      // No point in continuing if we don't have an imports object.
      thrower_->TypeError(
          "Imports argument must be present and must be an object");
      return;
    }

    DirectHandle<String> module_name =
        WasmModuleObject::ExtractUtf8StringFromModuleBytes(
            isolate_, wire_bytes_, import.module_name, kInternalize);

    DirectHandle<String> import_name =
        WasmModuleObject::ExtractUtf8StringFromModuleBytes(
            isolate_, wire_bytes_, import.field_name, kInternalize);

    MaybeDirectHandle<Object> result =
        LookupImport(index, module_name, import_name);
    if (thrower_->error()) {
      return;
    }
    DirectHandle<Object> value = result.ToHandleChecked();
    sanitized_imports_[index] = value;
  }
}

bool InstanceBuilder::ProcessImportedFunction(int import_index,
                                              DirectHandle<Object> value,
                                              WellKnownImport preknown_import) {
  const WasmImport& import = module_->import_table[import_index];
  uint32_t func_index = import.index;
  const WasmFunction& wasm_func = module_->functions[func_index];
  SharedFlag function_is_shared = module_->type(wasm_func.sig_index).is_shared;
  // Function imports must be callable.
  if (!IsCallable(*value)) {
    if (!IsWasmSuspendingObject(*value)) {
      thrower_->LinkError("%s: function import requires a callable",
                          ImportName(import_index).c_str());
      return false;
    }
    DCHECK(IsCallable(Cast<WasmSuspendingObject>(*value)->callable()));
  }
  // Store any {WasmExternalFunction} callable in the instance before the call
  // is resolved to preserve its identity. This handles exported functions as
  // well as functions constructed via other means (e.g. WebAssembly.Function).
  if (WasmExternalFunction::IsWasmExternalFunction(*value)) {
    trusted_data_->func_refs()->set(
        func_index, Cast<WasmExternalFunction>(*value)->func_ref());
  }
  auto callable = Cast<JSReceiver>(value);
  CanonicalTypeIndex sig_index = module_->canonical_sig_id(wasm_func.sig_index);
  const CanonicalSig* expected_sig =
      GetTypeCanonicalizer()->LookupFunctionSignature(sig_index);
  CanonicalValueType expected_type = CanonicalValueType::Ref(
      sig_index, function_is_shared, RefTypeKind::kFunction);
  if (wasm_func.exact) expected_type = expected_type.AsExact();
  ResolvedWasmImport resolved(trusted_data_, func_index, callable,
                              expected_type, expected_sig, preknown_import);
  if (resolved.well_known_status() != WellKnownImport::kGeneric &&
      v8_flags.trace_wasm_inlining) {
    PrintF("[import %d is well-known built-in %s]\n", import_index,
           WellKnownImportName(resolved.well_known_status()));
  }
  well_known_imports_.push_back(resolved.well_known_status());
  ImportCallKind kind = resolved.kind();
  callable = resolved.callable();
  DirectHandle<WasmFunctionData> trusted_function_data =
      resolved.trusted_function_data();
  ImportedFunctionEntry imported_entry(trusted_data_, func_index);
  switch (kind) {
    case ImportCallKind::kLinkError:
      thrower_->LinkError(
          "%s: imported function does not match the expected type",
          ImportName(import_index).c_str());
      return false;

    case ImportCallKind::kWasmToWasm: {
      // The imported function is a Wasm function from another instance.
      auto function_data =
          TrustedCast<WasmExportedFunctionData>(trusted_function_data);
      // The import reference is the trusted instance data itself.
      Tagged<WasmTrustedInstanceData> instance_data =
          function_data->instance_data();
      CHECK_GE(function_data->function_index(),
               instance_data->module()->num_imported_functions);
      WasmCodePointer imported_target =
          instance_data->GetCallTarget(function_data->function_index());
      imported_entry.SetWasmToWasm(instance_data, imported_target
#if V8_ENABLE_DRUMBRAKE
                                   ,
                                   function_data->function_index()
#endif  // V8_ENABLE_DRUMBRAKE
      );
      return true;
    }

    case ImportCallKind::kReexportedJSFunction: {
      DisallowGarbageCollection no_gc;
      auto function_data =
          TrustedCast<WasmExportedFunctionData>(trusted_function_data);
      Tagged<WasmTrustedInstanceData> instance_data =
          function_data->instance_data();
      int imported_func_index = function_data->function_index();
      CHECK_LT(imported_func_index,
               instance_data->module()->num_imported_functions);
      Tagged<WasmImportData> import_data = TrustedCast<WasmImportData>(
          instance_data->dispatch_table_for_imports()->implicit_arg(
              imported_func_index));
      DCHECK_EQ(import_data->sig()->signature_hash(),
                expected_sig->signature_hash());
      std::optional<std::shared_ptr<wasm::WasmWrapperHandle>> wrapper_handle =
          instance_data->dispatch_table_for_imports()->MaybeGetWrapperHandle(
              imported_func_index);
      DCHECK(!v8_flags.wasm_jitless);
      CHECK(wrapper_handle.has_value());
      imported_entry.SetReexportedJSFunction(import_data,
                                             *std::move(wrapper_handle));
      return true;
    }

    case ImportCallKind::kWasmToJSFastApi: {
#ifdef V8_ENABLE_TURBOFAN
      DCHECK(IsJSFunction(*callable) || IsJSBoundFunction(*callable));

      std::shared_ptr<wasm::WasmWrapperHandle> wrapper_handle =
          GetWasmImportWrapperCache()->CompileWasmJsFastCallWrapper(
              isolate_, callable, expected_sig);

      imported_entry.SetWasmToWrapper(isolate_, callable,
                                      std::move(wrapper_handle), kNoSuspend,
                                      expected_sig);
      return true;
#else
      UNREACHABLE();
#endif
    }
    case ImportCallKind::kRuntimeTypeError:
    case ImportCallKind::kJSFunctionUndefinedReceiver:
    case ImportCallKind::kJSFunctionSameRealmReceiver:
    case ImportCallKind::kJSFunctionCrossRealmReceiver:
    case ImportCallKind::kUseCallBuiltin:
    case ImportCallKind::kWasmToCapi:
      // These cases are handled below.
      break;
  }

  if (v8_flags.wasm_jitless) {
    imported_entry.SetWasmToWrapper(isolate_, callable, {}, kNoSuspend,
                                    expected_sig);
    return true;
  }

  WasmImportWrapperCache* cache = GetWasmImportWrapperCache();
  std::shared_ptr<wasm::WasmWrapperHandle> wrapper_handle = cache->Get(
      isolate_,
      {kind, expected_sig, resolved.expected_arity(), resolved.suspend()});

  imported_entry.SetWasmToWrapper(isolate_, callable, std::move(wrapper_handle),
                                  resolved.suspend(), expected_sig);

  return true;
}

bool InstanceBuilder::ProcessImportedTable(int import_index, int table_index,
                                           DirectHandle<Object> value) {
  const WasmTable& table = module_->tables[table_index];

  if (!IsWasmTableObject(*value)) {
    thrower_->LinkError("%s: table import requires a WebAssembly.Table",
                        ImportName(import_index).c_str());
    return false;
  }
  DirectHandle<WasmTableObject> table_object = Cast<WasmTableObject>(value);

  uint32_t imported_table_size =
      static_cast<uint32_t>(table_object->current_length());
  if (imported_table_size < table.initial_size) {
    thrower_->LinkError("table import %d is smaller than initial %u, got %u",
                        import_index, table.initial_size, imported_table_size);
    return false;
  }

  if (table.has_maximum_size) {
    std::optional<uint64_t> max_size = table_object->maximum_length_u64();
    if (!max_size) {
      thrower_->LinkError(
          "table import %d has no maximum length; required: %" PRIu64,
          import_index, table.maximum_size);
      return false;
    }
    if (*max_size > table.maximum_size) {
      thrower_->LinkError("table import %d has a larger maximum size %" PRIx64
                          " than the module's declared maximum %" PRIu64,
                          import_index, *max_size, table.maximum_size);
      return false;
    }
  }

  if (table.address_type != table_object->address_type()) {
    thrower_->LinkError("cannot import %s table as %s",
                        AddressTypeToStr(table_object->address_type()),
                        AddressTypeToStr(table.address_type));
    return false;
  }

  const WasmModule* table_type_module =
      table_object->has_trusted_data()
          ? table_object->trusted_data(isolate_)->module()
          : nullptr;

  // We need to check type equivalence (rather than subtyping) because tables
  // are mutable: we cannot allow the importing module to write supertyped
  // values into a subtyped table.
  if (!EquivalentTypes(table.type, table_object->type(table_type_module),
                       module_, table_type_module)) {
    thrower_->LinkError("%s: imported table does not match the expected type",
                        ImportName(import_index).c_str());
    return false;
  }

  // Note: {trusted_instance_data} is selected by the caller to be the
  // shared or non-shared part, depending on {table.shared}.
  trusted_data_->tables()->set(table_index, *table_object);
  Tagged<WasmDispatchTable> dispatch_table =
      table_object->trusted_dispatch_table(isolate_);
  if (IsSubtypeOf(table.type, kWasmFuncRef, module_)) {
    SBXCHECK(dispatch_table !=
             *isolate_->factory()->empty_wasm_dispatch_table());
    SBXCHECK_EQ(dispatch_table->table_type(),
                module_->canonical_type(table.type));
    SBXCHECK_GE(dispatch_table->length(), table.initial_size);
  } else {
    // Hardening: for non-funcref tables, the dispatch table must be empty.
    // This is not strictly necessary for sandbox safety as these tables are
    // not sensitive to CFI, but it prevents an attacker from placing a wrongly
    // typed trusted_dispatch_table in trusted memory.
    SBXCHECK_EQ(dispatch_table,
                *isolate_->factory()->empty_wasm_dispatch_table());
  }
  trusted_data_->dispatch_tables()->set(table_index, dispatch_table);
  if (table_index == 0) {
    trusted_data_->set_dispatch_table0(dispatch_table);
  }
  return true;
}

bool InstanceBuilder::ProcessImportedWasmGlobalObject(
    int import_index, const WasmGlobal& global,
    DirectHandle<WasmGlobalObject> global_object) {
  if (static_cast<bool>(global_object->is_mutable()) != global.mutability) {
    thrower_->LinkError(
        "%s: imported global does not match the expected mutability",
        ImportName(import_index).c_str());
    return false;
  }

  wasm::ValueType actual_type = global_object->unsafe_type();
  SBXCHECK(actual_type.is_valid());
  const WasmModule* source_module = nullptr;
  if (global_object->has_trusted_data()) {
    source_module = global_object->trusted_data(isolate_)->module();
    SBXCHECK(!actual_type.has_index() ||
             source_module->has_type(actual_type.ref_index()));
  } else {
    // We don't have a module, so we wouldn't know what to do with a
    // module-relative type index.
    // Note: since we just read a type from the untrusted heap, this can't
    // be a real security boundary; we just use SBXCHECK to make it obvious
    // to fuzzers that crashing here due to corruption is safe.
    SBXCHECK(!actual_type.has_index());
  }

  bool valid_type =
      global.mutability
          ? EquivalentTypes(actual_type, global.type, source_module, module_)
          : IsSubtypeOf(actual_type, global.type, source_module, module_);

  if (!valid_type) {
    thrower_->LinkError("%s: imported global does not match the expected type",
                        ImportName(import_index).c_str());
    return false;
  }
  if (global.mutability) {
    DCHECK_LT(global.mutable_imported_global_index,
              module_->num_imported_mutable_globals);
    trusted_data_->imported_mutable_globals_buffers()->set(
        global.mutable_imported_global_index, global_object->buffer());
    trusted_data_->imported_mutable_globals_offsets()->set(
        global.mutable_imported_global_index, global_object->offset());
    return true;
  }

  WasmValue value;
  switch (global.type.kind()) {
    case kI32:
      value = WasmValue(global_object->GetI32());
      break;
    case kI64:
      value = WasmValue(global_object->GetI64());
      break;
    case kF32:
      value = WasmValue(global_object->GetF32());
      break;
    case kF64:
      value = WasmValue(global_object->GetF64());
      break;
    case kS128:
      value = WasmValue(global_object->GetS128RawBytes(), kWasmS128);
      break;
    case kRef:
    case kRefNull:
      value = WasmValue(global_object->GetRef(),
                        module_->canonical_type(global.type));
      break;
    case kVoid:
    case kTop:
    case kBottom:
    case kI8:
    case kI16:
    case kF16:
      UNREACHABLE();
  }

  WriteGlobalValue(global, value);
  return true;
}

bool InstanceBuilder::ProcessImportedGlobal(int import_index, int global_index,
                                            DirectHandle<Object> value) {
  // Immutable global imports are converted to numbers and written into
  // the {untagged_globals_} array buffer.
  //
  // Mutable global imports instead have their backing array buffers
  // referenced by this instance, and store the address of the imported
  // global in the {imported_mutable_globals_} array.
  const WasmGlobal& global = module_->globals[global_index];

  // SIMD proposal allows modules to define an imported v128 global, and only
  // supports importing a WebAssembly.Global object for this global, but also
  // defines constructing a WebAssembly.Global of v128 to be a TypeError.
  // We *should* never hit this case in the JS API, but the module should should
  // be allowed to declare such a global (no validation error).
  if (global.type == kWasmS128 && !IsWasmGlobalObject(*value)) {
    thrower_->LinkError(
        "%s: global import of type v128 must be a WebAssembly.Global",
        ImportName(import_index).c_str());
    return false;
  }

  if (IsWasmGlobalObject(*value)) {
    auto global_object = Cast<WasmGlobalObject>(value);
    return ProcessImportedWasmGlobalObject(import_index, global, global_object);
  }

  if (global.mutability) {
    thrower_->LinkError(
        "%s: imported mutable global must be a WebAssembly.Global object",
        ImportName(import_index).c_str());
    return false;
  }

  if (global.type.is_ref()) {
    const char* error_message;
    DirectHandle<Object> wasm_value;
    if (!wasm::JSToWasmObject(isolate_, module_, value, global.type,
                              &error_message)
             .ToHandle(&wasm_value)) {
      thrower_->LinkError("%s: %s", ImportName(import_index).c_str(),
                          error_message);
      return false;
    }
    WriteGlobalValue(
        global, WasmValue(wasm_value, module_->canonical_type(global.type)));
    return true;
  }

  if (IsNumber(*value) && global.type != kWasmI64) {
    double number_value = Object::NumberValue(*value);
    // The Wasm-BigInt proposal currently says that i64 globals may
    // only be initialized with BigInts. See:
    // https://github.com/WebAssembly/JS-BigInt-integration/issues/12
    WasmValue wasm_value =
        global.type == kWasmI32   ? WasmValue(DoubleToInt32(number_value))
        : global.type == kWasmF32 ? WasmValue(DoubleToFloat32(number_value))
                                  : WasmValue(number_value);
    WriteGlobalValue(global, wasm_value);
    return true;
  }

  if (global.type == kWasmI64 && IsBigInt(*value)) {
    WriteGlobalValue(global, WasmValue(Cast<BigInt>(*value)->AsInt64()));
    return true;
  }

  thrower_->LinkError(
      "%s: global import must be a number, valid Wasm reference, or "
      "WebAssembly.Global object",
      ImportName(import_index).c_str());
  return false;
}

// Process the imports, including functions, tables, and globals, in
// order, loading them from the {ffi_} object. Returns true on success.
bool InstanceBuilder::ProcessImports() {
#if DEBUG
  int num_imported_functions = 0;
  int num_imported_tables = 0;
#endif  // DEBUG

  DCHECK_EQ(module_->import_table.size(), sanitized_imports_.size());

  const WellKnownImportsList& preknown_imports =
      module_->type_feedback.well_known_imports;
  int num_imports = static_cast<int>(module_->import_table.size());
  for (int index = 0; index < num_imports; ++index) {
    const WasmImport& import = module_->import_table[index];

    DirectHandle<Object> value = sanitized_imports_[index];

    switch (import.kind) {
      case kExternalFunction:
      case kExternalExactFunction: {
        uint32_t func_index = import.index;
#if DEBUG
        DCHECK_EQ(num_imported_functions, func_index);
        num_imported_functions++;
#endif  // DEBUG
        if (!ProcessImportedFunction(index, value,
                                     preknown_imports.get(func_index))) {
          return false;
        }
        break;
      }
      case kExternalTable: {
        uint32_t table_index = import.index;
#if DEBUG
        DCHECK_EQ(table_index, num_imported_tables);
        num_imported_tables++;
#endif  // DEBUG
        if (!ProcessImportedTable(index, table_index, value)) {
          return false;
        }
        break;
      }
      case kExternalMemory:
        // Imported memories are already handled earlier via
        // {ProcessImportedMemories}.
        break;
      case kExternalGlobal: {
        if (!ProcessImportedGlobal(index, import.index, value)) {
          return false;
        }
        break;
      }
      case kExternalTag: {
        // TODO(14616): Implement shared tags.
        if (!IsWasmTagObject(*value)) {
          thrower_->LinkError("%s: tag import requires a WebAssembly.Tag",
                              ImportName(index).c_str());
          return false;
        }
        DirectHandle<WasmTagObject> imported_tag = Cast<WasmTagObject>(value);
        if (!imported_tag->MatchesSignature(module_->canonical_sig_id(
                module_->tags[import.index].sig_index))) {
          thrower_->LinkError(
              "%s: imported tag does not match the expected type",
              ImportName(index).c_str());
          return false;
        }
        Tagged<Object> tag = imported_tag->tag();
        DCHECK(IsUndefined(trusted_data_->tags_table()->get(import.index)));
        trusted_data_->tags_table()->set(import.index, tag);
        tags_wrappers_[import.index] = imported_tag;
        break;
      }
      default:
        UNREACHABLE();
    }
  }
  if (!well_known_imports_.empty()) {
    native_module_->UpdateWellKnownImports(base::VectorOf(well_known_imports_));
  }
  return true;
}

bool InstanceBuilder::ProcessImportedMemories(
    DirectHandle<FixedArray> imported_memory_objects) {
  DCHECK_EQ(module_->import_table.size(), sanitized_imports_.size());

  int num_imports = static_cast<int>(module_->import_table.size());
  for (int import_index = 0; import_index < num_imports; ++import_index) {
    const WasmImport& import = module_->import_table[import_index];

    if (import.kind != kExternalMemory) continue;

    DirectHandle<Object> value = sanitized_imports_[import_index];

    if (!IsWasmMemoryObject(*value)) {
      thrower_->LinkError(
          "%s: memory import must be a WebAssembly.Memory object",
          ImportName(import_index).c_str());
      return false;
    }
    uint32_t memory_index = import.index;
    auto memory_object = Cast<WasmMemoryObject>(value);

    CppGCManaged<BackingStore>::Ptr backing_store =
        memory_object->backing_store();
#ifdef DEBUG
    if (Tagged<JSArrayBuffer> buffer;
        TryCast(memory_object->array_buffer(), &buffer)) {
      DCHECK_EQ(backing_store, buffer->GetBackingStore());
      DCHECK_EQ(backing_store->is_shared(), buffer->is_shared());
      size_t buffer_byte_length = buffer->GetByteLength();
      if (backing_store->is_shared()) {
        // Note: For shared memory, the backing store might have just grown in
        // another thread. Read the buffer's byte length first in case it is a
        // growable SharedArrayBuffer (which also reads from the backing store).
        DCHECK_GE(backing_store->byte_length(), buffer_byte_length);
      } else {
        DCHECK_EQ(backing_store->byte_length(), buffer_byte_length);
      }
    }
#endif  // DEBUG
    uint32_t imported_cur_pages =
        static_cast<uint32_t>(backing_store->byte_length() / kWasmPageSize);
    const WasmMemory* memory = &module_->memories[memory_index];
    AddressType imported_address_type = backing_store->is_wasm_memory64()
                                            ? AddressType::kI64
                                            : AddressType::kI32;
    if (memory->address_type != imported_address_type) {
      thrower_->LinkError("cannot import %s memory as %s",
                          AddressTypeToStr(imported_address_type),
                          AddressTypeToStr(memory->address_type));
      return false;
    }
    if (imported_cur_pages < memory->initial_pages) {
      thrower_->LinkError(
          "%s: memory import has %u pages which is smaller than the declared "
          "initial of %u",
          ImportName(import_index).c_str(), imported_cur_pages,
          memory->initial_pages);
      return false;
    }
    int32_t imported_maximum_pages = memory_object->maximum_pages();
    if (memory->has_maximum_pages) {
      if (imported_maximum_pages < 0) {
        thrower_->LinkError(
            "%s: memory import has no maximum limit, expected at most %u",
            ImportName(import_index).c_str(), imported_maximum_pages);
        return false;
      }
      if (static_cast<uint64_t>(imported_maximum_pages) >
          memory->maximum_pages) {
        thrower_->LinkError(
            "%s: memory import has a larger maximum size %u than the "
            "module's declared maximum %" PRIu64,
            ImportName(import_index).c_str(), imported_maximum_pages,
            memory->maximum_pages);
        return false;
      }
    }
    if (memory->is_shared != backing_store->is_shared()) {
      thrower_->LinkError(
          "%s: mismatch in shared state of memory, declared = %d, imported = "
          "%d",
          ImportName(import_index).c_str(), memory->is_shared.value(),
          backing_store->is_shared().value());
      return false;
    }

    DCHECK_EQ(ReadOnlyRoots{isolate_}.undefined_value(),
              imported_memory_objects->get(memory_index));
    imported_memory_objects->set(memory_index, *memory_object);
  }
  return true;
}

template <typename T>
T* InstanceBuilder::GetRawUntaggedGlobalPtr(const WasmGlobal& global) {
  DCHECK(!global.type.is_ref());
  return reinterpret_cast<T*>(
      untagged_globals_->address() +
      ByteArray::OffsetOfElementAt(global.index_in_buffer));
}

// Process initialization of globals.
void InstanceBuilder::InitGlobals() {
  for (const WasmGlobal& global : module_->globals) {
    DCHECK_IMPLIES(global.imported, !global.init.is_set());
    if (!global.init.is_set()) continue;

    ValueOrError result =
        EvaluateConstantExpression(&init_expr_zone_, global.init, global.type,
                                   module_, isolate_, trusted_data_);
    if (MaybeMarkError(result, thrower_)) return;

    if (global.type.is_ref()) {
      tagged_globals_->set(global.index_in_buffer, *to_value(result).to_ref());
    } else {
      to_value(result).CopyTo(GetRawUntaggedGlobalPtr<uint8_t>(global));
    }
  }
}

// Allocate memory for a module instance as a new JSArrayBuffer.
MaybeDirectHandle<WasmMemoryObject> InstanceBuilder::AllocateMemory(
    uint32_t memory_index) {
  const WasmMemory& memory = module_->memories[memory_index];
  int initial_pages = static_cast<int>(memory.initial_pages);
  int maximum_pages = memory.has_maximum_pages
                          ? static_cast<int>(memory.maximum_pages)
                          : WasmMemoryObject::kNoMaximum;

  MaybeDirectHandle<WasmMemoryObject> maybe_memory_object =
      WasmMemoryObject::New(isolate_, initial_pages, maximum_pages,
                            memory.is_shared, memory.address_type);
  if (maybe_memory_object.is_null()) {
    thrower_->RangeError(
        "Out of memory: Cannot allocate Wasm memory for new instance");
    return {};
  }
  return maybe_memory_object;
}

// Process the exports, creating wrappers for functions, tables, memories,
// globals, and exceptions.
void InstanceBuilder::ProcessExports() {
  std::unordered_map<int, IndirectHandle<Object>> imported_globals;

  // If an imported WebAssembly global gets exported, the export has to be
  // identical to to import. Therefore we cache all re-exported globals
  // in a map here.
  // Note: re-exported functions must also preserve their identity; they
  // have already been cached in the instance by {ProcessImportedFunction}.
  for (size_t index = 0, end = module_->import_table.size(); index < end;
       ++index) {
    const WasmImport& import = module_->import_table[index];
    if (import.kind == kExternalGlobal &&
        module_->globals[import.index].exported) {
      DirectHandle<Object> value = sanitized_imports_[index];
      if (IsWasmGlobalObject(*value)) {
        imported_globals[import.index] = indirect_handle(value, isolate_);
      }
    }
  }

  DirectHandle<JSObject> exports_object =
      isolate_->factory()->NewJSObjectWithNullProto();
  trusted_data_->instance_object()->set_exports_object(*exports_object);

  // Switch the exports object to dictionary mode and allocate enough storage
  // for the expected number of exports.
  DCHECK(exports_object->HasFastProperties());
  JSObject::NormalizeProperties(
      isolate_, exports_object, KEEP_INOBJECT_PROPERTIES,
      static_cast<int>(module_->export_table.size()), "WasmExportsObject");

  PropertyDescriptor desc;
  desc.set_writable(false);
  desc.set_enumerable(true);
  desc.set_configurable(false);

  const PropertyDetails details{PropertyKind::kData, desc.ToAttributes(),
                                PropertyConstness::kMutable};

  // Process each export in the export table.
  for (const WasmExport& exp : module_->export_table) {
    DirectHandle<String> name =
        WasmModuleObject::ExtractUtf8StringFromModuleBytes(
            isolate_, wire_bytes_, exp.name, kInternalize);
    DirectHandle<JSAny> value;
    switch (exp.kind) {
      case kExternalFunction: {
        // Wrap and export the code as a JSFunction.
        DirectHandle<WasmFuncRef> func_ref =
            WasmTrustedInstanceData::GetOrCreateFuncRef(
                isolate_, trusted_data_, exp.index, kPrecreateExternal);
        DirectHandle<WasmInternalFunction> internal_function{
            func_ref->internal(isolate_), isolate_};
        DirectHandle<JSFunction> wasm_external_function =
            WasmInternalFunction::GetOrCreateExternal(internal_function);
        value = wasm_external_function;
        break;
      }
      case kExternalTable: {
        value = direct_handle(
            Cast<JSAny>(trusted_data_->tables()->get(exp.index)), isolate_);
        break;
      }
      case kExternalMemory: {
        // Export the memory as a WebAssembly.Memory object. A WasmMemoryObject
        // should already be available if the module has memory, since we always
        // create or import it when building an WasmInstanceObject.
        value =
            direct_handle(trusted_data_->memory_object(exp.index), isolate_);
        break;
      }
      case kExternalGlobal: {
        const WasmGlobal& global = module_->globals[exp.index];
        if (global.imported) {
          auto cached_global = imported_globals.find(exp.index);
          if (cached_global != imported_globals.end()) {
            value = Cast<JSAny>(cached_global->second);
            break;
          }
        }

        Tagged<WasmGlobalObject::BufferType> buffer;
        uint32_t offset;
        if (global.mutability && global.imported) {
          buffer = Cast<WasmGlobalObject::BufferType>(
              trusted_data_->imported_mutable_globals_buffers()->get(
                  global.mutable_imported_global_index));
          offset = static_cast<uint32_t>(
              trusted_data_->imported_mutable_globals_offsets()->get(
                  global.mutable_imported_global_index));
        } else {
          if (global.type.is_ref()) {
            buffer = trusted_data_->tagged_globals_buffer();
            offset = FixedArray::OffsetOfElementAt(global.index_in_buffer);
          } else {
            buffer = trusted_data_->untagged_globals_buffer();
            offset = ByteArray::OffsetOfElementAt(global.index_in_buffer);
          }
        }

        // Note: For mutable imported globals we store the offset adjusted for
        // `kHeapObjectTag` (so it's an offset from the tagged address). This
        // avoids having to subtract that on every access, making generated code
        // smaller.
        offset -= kHeapObjectTag;

        // Since the global's buffer is always provided, allocation should never
        // fail.
        value = WasmGlobalObject::New(isolate_, trusted_data_,
                                      direct_handle(buffer, isolate_),
                                      global.type, offset, global.mutability)
                    .ToHandleChecked();
        break;
      }
      case kExternalTag: {
        const WasmTag& tag = module_->tags[exp.index];
        DirectHandle<WasmTagObject> wrapper = tags_wrappers_[exp.index];
        if (wrapper.is_null()) {
          DirectHandle<HeapObject> tag_object(
              Cast<HeapObject>(trusted_data_->tags_table()->get(exp.index)),
              isolate_);
          CanonicalTypeIndex sig_index =
              module_->canonical_sig_id(tag.sig_index);
          // TODO(42204563): Support shared tags.
          wrapper = WasmTagObject::New(isolate_, tag.sig, sig_index, tag_object,
                                       trusted_data_);
          tags_wrappers_[exp.index] = wrapper;
        }
        value = wrapper;
        break;
      }
      case kExternalExactFunction:
      default:
        UNREACHABLE();
    }

    uint32_t index;
    if (V8_UNLIKELY(name->AsArrayIndex(&index))) {
      // Add a data element.
      JSObject::AddDataElement(isolate_, exports_object, index, value,
                               details.attributes());
    } else {
      // Add a property to the dictionary.
      JSObject::SetNormalizedProperty(exports_object, name, value, details)
          .Check();
    }
  }

  // Switch back to fast properties if possible.
  JSObject::MigrateSlowToFast(exports_object, 0, "WasmExportsObjectFinished");

  // A well-timed concurrent mutation attack might manage to achieve
  // execution of user code here; that's why ProcessExports() runs as
  // part of Build_Phase2().
  CHECK(JSReceiver::SetIntegrityLevel(isolate_, exports_object, FROZEN,
                                      kDontThrow)
            .FromMaybe(false));
}

namespace {
V8_INLINE void SetFunctionTablePlaceholder(
    Isolate* isolate,
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data,
    DirectHandle<WasmTableObject> table_object,
    DirectHandle<WasmDispatchTable> dispatch_table, uint32_t entry_index,
    uint32_t func_index) {
  Tagged<WasmFuncRef> func_ref;
  if (trusted_instance_data->try_get_func_ref(func_index, &func_ref)) {
    // Imported functions from another instance have a pre-populated `func_ref`
    // whose canonical signature may be a proper subtype of this module's import
    // signature. Populate both the table entry and the dispatch table from
    // `func_ref` so they stay consistent and preserve the original signature.
    WasmTableObject::SetFunctionTableEntry(isolate, table_object,
                                           dispatch_table, entry_index,
                                           direct_handle(func_ref, isolate));
    return;
  }
  const WasmModule* module = trusted_instance_data->module();
  const WasmFunction* function = &module->functions[func_index];
  WasmTableObject::SetFunctionTablePlaceholder(
      isolate, table_object, entry_index, trusted_instance_data, func_index);
  WasmTableObject::UpdateDispatchTable(isolate, dispatch_table, entry_index,
                                       function, trusted_instance_data
#if V8_ENABLE_DRUMBRAKE
                                       ,
                                       func_index
#endif  // V8_ENABLE_DRUMBRAKE
  );
}

V8_INLINE void SetFunctionTableNullEntry(
    Isolate* isolate, DirectHandle<WasmTableObject> table_object,
    DirectHandle<WasmDispatchTable> dispatch_table, uint32_t entry_index) {
  table_object->entries()->set(entry_index, ReadOnlyRoots{isolate}.wasm_null());
  dispatch_table->Clear(entry_index, WasmDispatchTable::kExistingEntry);
}
}  // namespace

void InstanceBuilder::SetTableInitialValues() {
  for (int table_index = 0;
       table_index < static_cast<int>(module_->tables.size()); ++table_index) {
    const WasmTable& table = module_->tables[table_index];
    // We must not modify imported tables yet when this is run, because
    // we can't know yet whether the new instance can be successfully
    // initialized.
    DCHECK_IMPLIES(table.imported, !table.initial_value.is_set());
    if (!table.initial_value.is_set()) continue;
    DirectHandle<WasmTableObject> table_object(
        Cast<WasmTableObject>(trusted_data_->tables()->get(table_index)),
        isolate_);
    bool is_function_table = IsSubtypeOf(table.type, kWasmFuncRef, module_);
    DirectHandle<WasmDispatchTable> dispatch_table(
        trusted_data_->dispatch_table(table_index), isolate_);
    if (is_function_table &&
        table.initial_value.kind() == ConstantExpression::Kind::kRefFunc) {
      for (uint32_t entry_index = 0; entry_index < table.initial_size;
           entry_index++) {
        SetFunctionTablePlaceholder(isolate_, trusted_data_, table_object,
                                    dispatch_table, entry_index,
                                    table.initial_value.index());
      }
    } else if (is_function_table && table.initial_value.kind() ==
                                        ConstantExpression::Kind::kRefNull) {
      for (uint32_t entry_index = 0; entry_index < table.initial_size;
           entry_index++) {
        SetFunctionTableNullEntry(isolate_, table_object, dispatch_table,
                                  entry_index);
      }
    } else {
      ValueOrError result = EvaluateConstantExpression(
          &init_expr_zone_, table.initial_value, table.type, module_, isolate_,
          trusted_data_);
      if (MaybeMarkError(result, thrower_)) return;
      for (uint32_t entry_index = 0; entry_index < table.initial_size;
           entry_index++) {
        WasmTableObject::Set(isolate_, table_object, dispatch_table,
                             entry_index, to_value(result).to_ref());
      }
    }
  }
}

namespace {

enum FunctionComputationMode { kLazyFunctionsAndNull, kStrictFunctionsAndNull };

// If {function_mode == kLazyFunctionsAndNull}, may return a function index
// instead of computing a function object, and {WasmValue(-1)} instead of null.
// Assumes the underlying module is verified.
// Resets {zone}, so make sure it contains no useful data.
ValueOrError ConsumeElementSegmentEntry(
    Zone* zone, Isolate* isolate,
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data,
    const WasmElemSegment& segment, Decoder& decoder,
    FunctionComputationMode function_mode) {
  const WasmModule* module = trusted_instance_data->module();
  if (segment.element_type == WasmElemSegment::kFunctionIndexElements) {
    uint32_t function_index = decoder.consume_u32v();
    return function_mode == kStrictFunctionsAndNull
               ? EvaluateConstantExpression(
                     zone, ConstantExpression::RefFunc(function_index),
                     segment.type, module, isolate, trusted_instance_data)
               : ValueOrError(WasmValue(function_index));
  }

  switch (static_cast<WasmOpcode>(*decoder.pc())) {
    case kExprRefFunc: {
      auto [function_index, length] =
          decoder.read_u32v<Decoder::FullValidationTag>(decoder.pc() + 1,
                                                        "ref.func");
      if (V8_LIKELY(decoder.lookahead(1 + length, kExprEnd))) {
        decoder.consume_bytes(length + 2);
        return function_mode == kStrictFunctionsAndNull
                   ? EvaluateConstantExpression(
                         zone, ConstantExpression::RefFunc(function_index),
                         segment.type, module, isolate, trusted_instance_data)
                   : ValueOrError(WasmValue(function_index));
      }
      break;
    }
    case kExprRefNull: {
      WasmDetectedFeatures detected;
      auto [heap_type, length] =
          value_type_reader::read_heap_type<Decoder::FullValidationTag>(
              &decoder, decoder.pc() + 1, WasmEnabledFeatures::All(),
              &detected);
      value_type_reader::Populate(&heap_type, module);
      if (V8_LIKELY(decoder.lookahead(1 + length, kExprEnd))) {
        decoder.consume_bytes(length + 2);
        return function_mode == kStrictFunctionsAndNull
                   ? EvaluateConstantExpression(
                         zone, ConstantExpression::RefNull(heap_type),
                         segment.type, module, isolate, trusted_instance_data)
                   : WasmValue(int32_t{-1});
      }
      break;
    }
    default:
      break;
  }

  auto sig = FixedSizeSignature<ValueType>::Returns(segment.type);
  // TODO(14616): Consider shared element segments.
  FunctionBody body(&sig, decoder.pc_offset(), decoder.pc(), decoder.end());
  WasmDetectedFeatures detected;
  ValueOrError result;
  {
    // We need a scope for the decoder because its destructor resets some Zone
    // elements, which has to be done before we reset the Zone afterwards.
    // We use FullValidationTag so we do not have to create another template
    // instance of WasmFullDecoder, which would cost us >50Kb binary code
    // size.
    WasmFullDecoder<Decoder::FullValidationTag, ConstantExpressionInterface,
                    kConstantExpression>
        full_decoder(zone, trusted_instance_data->module(),
                     WasmEnabledFeatures::All(), &detected, body,
                     trusted_instance_data->module(), isolate,
                     trusted_instance_data);

    full_decoder.DecodeFunctionBody();

    decoder.consume_bytes(static_cast<int>(full_decoder.pc() - decoder.pc()));

    result = full_decoder.interface().has_error()
                 ? ValueOrError(full_decoder.interface().error())
                 : ValueOrError(full_decoder.interface().computed_value());
  }

  zone->Reset();

  return result;
}

}  // namespace

std::optional<MessageTemplate> InitializeElementSegment(
    Isolate* isolate,
    DirectHandle<WasmTrustedInstanceData> trusted_instance_data,
    uint32_t segment_index, PrecreateExternal precreate_external_functions) {
  if (!IsUndefined(
          trusted_instance_data->element_segments()->get(segment_index))) {
    return {};
  }

  const NativeModule* native_module = trusted_instance_data->native_module();
  const WasmModule* module = native_module->module();
  const WasmElemSegment& elem_segment = module->elem_segments[segment_index];

  base::Vector<const uint8_t> segment_bytes =
      native_module->wire_bytes() + elem_segment.elements_wire_bytes_offset;

  Decoder decoder(segment_bytes);

  DirectHandle<FixedArray> result =
      isolate->factory()->NewFixedArray(elem_segment.element_count);

  if (elem_segment.element_type == WasmElemSegment::kFunctionIndexElements) {
    // Streamlining this path saves about 20ns per function.
    // {precreate_external_functions}, when applicable, saves another 80ns
    // per function.
    // For very large segments (thousands of functions), the macro
    // FOR_WITH_HANDLE_SCOPE saves another 50ns per function.
    size_t elem_count = elem_segment.element_count;
    const uint8_t* pc = decoder.pc();
    FOR_WITH_HANDLE_SCOPE(isolate, size_t i = 0, i, i < elem_count, i++) {
      // Not using {consume_u32v} to avoid validation overhead. At this point
      // we already know that the segment is valid.
      auto [function_index, length] =
          decoder.read_u32v<Decoder::NoValidationTag>(pc, "function index");
      pc += length;
      DirectHandle<WasmFuncRef> value =
          WasmTrustedInstanceData::GetOrCreateFuncRef(
              isolate, trusted_instance_data, function_index,
              precreate_external_functions);
      result->set(static_cast<int>(i), *value);
    }
  } else {
    Zone temp_zone{isolate->allocator(), "InitializeElementSegment"};
    for (size_t i = 0; i < elem_segment.element_count; ++i) {
      ValueOrError value = ConsumeElementSegmentEntry(
          &temp_zone, isolate, trusted_instance_data, elem_segment, decoder,
          kStrictFunctionsAndNull);
      if (is_error(value)) return {to_error(value)};
      result->set(static_cast<int>(i), *to_value(value).to_ref());
    }
  }

  trusted_instance_data->element_segments()->set(segment_index, *result);

  return {};
}

void InstanceBuilder::LoadTableSegments() {
  for (uint32_t segment_index = 0;
       segment_index < module_->elem_segments.size(); ++segment_index) {
    const WasmElemSegment& elem_segment = module_->elem_segments[segment_index];
    // Passive segments are not copied during instantiation.
    if (elem_segment.status != WasmElemSegment::kStatusActive) continue;

    const uint32_t table_index = elem_segment.table_index;

    const WasmTable* table = &module_->tables[table_index];
    size_t dest_offset;
    ValueOrError result =
        EvaluateConstantExpression(&init_expr_zone_, elem_segment.offset,
                                   table->is_table64() ? kWasmI64 : kWasmI32,
                                   module_, isolate_, trusted_data_);
    if (MaybeMarkError(result, thrower_)) return;
    if (table->is_table64()) {
      uint64_t dest_offset_64 = to_value(result).to_u64();
      // Clamp to {std::numeric_limits<size_t>::max()}, which is always an
      // invalid offset, so we always fail the bounds check below.
      DCHECK_GT(std::numeric_limits<size_t>::max(), wasm::max_table_size());
      dest_offset = static_cast<size_t>(std::min(
          dest_offset_64, uint64_t{std::numeric_limits<size_t>::max()}));
    } else {
      dest_offset = to_value(result).to_u32();
    }

    const size_t count = elem_segment.element_count;

    DirectHandle<WasmTableObject> table_object(
        Cast<WasmTableObject>(trusted_data_->tables()->get(table_index)),
        isolate_);
    if (!base::IsInBounds<size_t>(dest_offset, count,
                                  table_object->current_length())) {
      thrower_->RuntimeError("%s",
                             MessageFormatter::TemplateString(
                                 MessageTemplate::kWasmTrapTableOutOfBounds));
      return;
    }

    Decoder decoder(wire_bytes_ + elem_segment.elements_wire_bytes_offset);

    bool is_function_table =
        IsSubtypeOf(module_->tables[table_index].type, kWasmFuncRef, module_);

    DirectHandle<WasmDispatchTable> dispatch_table(
        trusted_data_->dispatch_table(table_index), isolate_);
    if (is_function_table) {
      for (size_t i = 0; i < count; i++) {
        int entry_index = static_cast<int>(dest_offset + i);
        ValueOrError computed_element = ConsumeElementSegmentEntry(
            &init_expr_zone_, isolate_, trusted_data_, elem_segment, decoder,
            kLazyFunctionsAndNull);
        if (MaybeMarkError(computed_element, thrower_)) return;

        WasmValue computed_value = to_value(computed_element);

        if (computed_value.type() == kWasmI32) {
          if (computed_value.to_i32() >= 0) {
            // TODO(42204563): Should this use trusted_data(table->shared)?
            SetFunctionTablePlaceholder(isolate_, trusted_data_, table_object,
                                        dispatch_table, entry_index,
                                        computed_value.to_i32());
          } else {
            SetFunctionTableNullEntry(isolate_, table_object, dispatch_table,
                                      entry_index);
          }
        } else {
          WasmTableObject::Set(isolate_, table_object, dispatch_table,
                               entry_index, computed_value.to_ref());
        }
      }
    } else {
      for (size_t i = 0; i < count; i++) {
        int entry_index = static_cast<int>(dest_offset + i);
        ValueOrError computed_element = ConsumeElementSegmentEntry(
            &init_expr_zone_, isolate_, trusted_data_, elem_segment, decoder,
            kStrictFunctionsAndNull);
        if (MaybeMarkError(computed_element, thrower_)) return;
        WasmTableObject::Set(isolate_, table_object, dispatch_table,
                             entry_index, to_value(computed_element).to_ref());
      }
    }
    // Active segment have to be set to empty after instance initialization
    // (much like passive segments after dropping).
    trusted_data_->element_segments()->set(
        segment_index, *isolate_->factory()->empty_fixed_array());
  }
}

void InstanceBuilder::InitializeTags() {
  DirectHandle<FixedArray> tags_table(trusted_data_->tags_table(), isolate_);
  const uint32_t tags_table_len = tags_table->length().value();
  for (uint32_t index = 0; index < tags_table_len; ++index) {
    if (!IsUndefined(tags_table->get(index))) continue;
    DirectHandle<WasmExceptionTag> tag = WasmExceptionTag::New(isolate_, index);
    tags_table->set(index, *tag);
  }
}

}  // namespace v8::internal::wasm

#undef TRACE

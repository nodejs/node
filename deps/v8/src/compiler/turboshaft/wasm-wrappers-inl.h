// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_TURBOSHAFT_WASM_WRAPPERS_INL_H_
#define V8_COMPILER_TURBOSHAFT_WASM_WRAPPERS_INL_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include "src/compiler/turboshaft/wasm-wrappers.h"
// Include the non-inl header before the rest of the headers.

#include "src/execution/simulator-base.h"
#include "src/objects/js-function-inl.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

template <typename Assembler>
void WasmWrapperTSGraphBuilder<Assembler>::AbortIfNot(
    V<Word32> condition, AbortReason abort_reason) {
  if (!v8_flags.debug_code) return;
  IF_NOT (condition) {
    V<Number> message_id =
        __ NumberConstant(static_cast<int32_t>(abort_reason));
    __ WasmCallRuntime(__ phase_zone(), Runtime::kAbort, {message_id},
                       __ NoContextConstant());
  }
}

template <typename Assembler>
auto WasmWrapperTSGraphBuilder<Assembler>::BuildChangeInt32ToNumber(
    compiler::turboshaft::V<Word32> value) -> V<Number> {
  // When inlining into JS, emit a "high-level" JS conversion to allow
  // further optimizations. These are lowered in the MachineLoweringPhase
  // in the JS pipeline.
  if (is_inlining_into_js_) {
    return __ ConvertInt32ToNumber(value);
  }

  // We expect most integers at runtime to be Smis, so it is important for
  // wrapper performance that Smi conversion be inlined.
  if constexpr (SmiValuesAre32Bits()) {
    return __ TagSmi(value);
  }
  DCHECK(SmiValuesAre31Bits());

  // Double value to test if value can be a Smi, and if so, to convert it.
  V<Tuple<Word32, Word32>> add = __ Int32AddCheckOverflow(value, value);
  V<Word32> ovf = __ template Projection<1>(add);
  ScopedVar<Number> result(this, OpIndex::Invalid());
  IF_NOT (UNLIKELY(ovf)) {
    // If it didn't overflow, the result is {2 * value} as pointer-sized
    // value.
    result = __ BitcastWord32ToSmi(__ template Projection<0>(add));
  } ELSE {
    // Otherwise, call builtin, to convert to a HeapNumber.
    result = CallBuiltin<WasmInt32ToHeapNumberDescriptor>(
        Builtin::kWasmInt32ToHeapNumber, Operator::kNoProperties, value);
  }
  return result;
}

template <typename Assembler>
auto WasmWrapperTSGraphBuilder<Assembler>::BuildChangeFloat64ToNumber(
    compiler::turboshaft::V<Float64> value) -> V<Number> {
  if (is_inlining_into_js_) {
    return __ ConvertFloat64ToNumber(value,
                                     CheckForMinusZeroMode::kCheckForMinusZero);
  }

  Label<Number> done(&Asm());
  Label<> outside_smi_range(&Asm());

  V<Word32> v32 = __ TruncateFloat64ToInt32OverflowUndefined(value);
  GOTO_IF_NOT(__ Float64Equal(value, __ ChangeInt32ToFloat64(v32)),
              outside_smi_range);

  // Preserve -0.0 as a HeapNumber rather than +0 Smi.
  IF (__ Word32Equal(v32, 0)) {
    GOTO_IF(__ Int32LessThan(__ Float64ExtractHighWord32(value), 0),
            outside_smi_range);
    GOTO(done, __ SmiConstant(Smi::zero()));
  }

  if constexpr (SmiValuesAre32Bits()) {
    GOTO(done, __ TagSmi(v32));
  } else {
    DCHECK(SmiValuesAre31Bits());
    V<Tuple<Word32, Word32>> add = __ Int32AddCheckOverflow(v32, v32);
    V<Word32> ovf = __ template Projection<1>(add);
    GOTO_IF(UNLIKELY(ovf), outside_smi_range);
    GOTO(done, __ BitcastWord32ToSmi(__ template Projection<0>(add)));
  }

  BIND(outside_smi_range);
  auto hn = __ template Allocate<HeapNumber>(
      sizeof(HeapNumber), AllocationType::kYoung, kTaggedAligned);
  __ InitializeField(hn, compiler::AccessBuilder::ForMap(),
                     __ template LoadRoot<RootIndex::kHeapNumberMap>());
  __ InitializeField(hn, compiler::AccessBuilder::ForHeapNumberValue(), value);
  GOTO(done, __ FinishInitialization(std::move(hn)));

  BIND(done, result);
  return result;
}

template <typename Assembler>
auto WasmWrapperTSGraphBuilder<Assembler>::BuildToJSFunctionRef(
    V<WasmFuncRef> ret, V<Context> context) -> V<Object> {
  V<WasmInternalFunction> internal = this->LoadInternalFunctionFromFuncRef(
      ret, LoadOp::Kind::TaggedBase().Immutable());
  V<Object> maybe_external = __ Load(internal, LoadOp::Kind::TaggedBase(),
                                     MemoryRepresentation::TaggedPointer(),
                                     offsetof(WasmInternalFunction, external_));
  ScopedVar<Object> result(this, OpIndex::Invalid());
  IF (__ TaggedEqual(maybe_external,
                     __ template LoadRoot<RootIndex::kUndefinedValue>())) {
    result = CallBuiltin<WasmInternalFunctionCreateExternalDescriptor>(
        Builtin::kWasmInternalFunctionCreateExternal, Operator::kNoProperties,
        internal, context);
  } ELSE {
    result = maybe_external;
  }
  return result;
}

template <typename Assembler>
auto WasmWrapperTSGraphBuilder<Assembler>::ToJS(OpIndex ret,
                                                CanonicalValueType type,
                                                V<Context> context)
    -> V<Object> {
  if (type.is_numeric()) {
    switch (type.numeric_kind()) {
      case NumericKind::kI32:
        return BuildChangeInt32ToNumber(ret);
      case NumericKind::kI64:
        return this->BuildChangeInt64ToBigInt(
            ret, StubCallMode::kCallBuiltinPointer);
      case NumericKind::kF32:
        return CallBuiltin<WasmFloat32ToNumberDescriptor>(
            Builtin::kWasmFloat32ToNumber, Operator::kNoProperties, ret);
      case NumericKind::kF64:
        return BuildChangeFloat64ToNumber(ret);
      case NumericKind::kS128:
      case NumericKind::kI8:
      case NumericKind::kI16:
      case NumericKind::kF16:
        UNREACHABLE();
    }
  }

  if (type.ref_type_kind() == wasm::RefTypeKind::kFunction) {
    // Function reference. Extract the external function.
    if (type.is_nullable()) {
      ScopedVar<Object> result(this, OpIndex::Invalid());
      IF (__ TaggedEqual(ret, __ template LoadRoot<RootIndex::kWasmNull>())) {
        result = __ template LoadRoot<RootIndex::kNullValue>();
      } ELSE {
        result = BuildToJSFunctionRef(V<WasmFuncRef>::Cast(ret), context);
      }
      return result;
    } else {
      // Non-nullable funcref.
      return BuildToJSFunctionRef(V<WasmFuncRef>::Cast(ret), context);
    }
  }

  // Always null.
  if (type.is_none_type()) return __ template LoadRoot<RootIndex::kNullValue>();

  Label<Object> done(&Asm());
  Label<> runtime(&Asm());

  bool is_abs = type.is_abstract_ref();
  bool is_any = is_abs && type.generic_kind() == GenericKind::kAny;
  bool is_eq = is_abs && type.generic_kind() == GenericKind::kEq;
  bool is_i31 = is_abs && type.generic_kind() == GenericKind::kI31;
  bool is_struct = is_abs && type.generic_kind() == GenericKind::kStruct;
  bool is_extern = is_abs && type.generic_kind() == GenericKind::kExtern;

  bool can_be_smi = is_any || is_eq || is_i31 || is_extern;

  bool can_be_shared_string =
      wasm::IsSubtypeOf(type, wasm::kWasmSharedExternRef) ||
      (type.is_shared() && is_any);

  bool must_be_descriptor =
      type.has_index() &&
      wasm::GetTypeCanonicalizer()->is_descriptor(type.ref_index());
  bool can_be_descriptor = must_be_descriptor || is_any || is_eq || is_struct;

  if (can_be_smi) {
    GOTO_IF(__ IsSmi(ret), done, ret);
  }
  if (type.is_nullable() && type.use_wasm_null()) {
    GOTO_IF(__ TaggedEqual(ret, __ template LoadRoot<RootIndex::kWasmNull>()),
            done, __ template LoadRoot<RootIndex::kNullValue>());
  }

#ifdef V8_IS_TSAN
  if (v8_flags.wasm_shared) {
    // Unshared anyref can hold shared objects.
    // TODO(jkummerow): ...but only when they came from any.convert_extern,
    // which means we would have previously applied the barrier on the
    // preceding to-extern conversion; so "|| is_any" is unnecessary here?
    if (type.is_shared() || is_any) {
      __ WasmCallRuntime(__ phase_zone(),
                         Runtime::kTsanAcquireForInitializationFence, {ret},
                         __ NoContextConstant(), CanThrow{false});
    }
  }
#endif  // V8_IS_TSAN

  // If we don't need the instance type, the load will be eliminated.
  V<Word32> instance_type = __ LoadInstanceTypeField(__ LoadMapField(ret));

  // We have to unshare shared strings before passing them to JS.
  if (can_be_shared_string) {
    V<Word32> is_string =
        __ Uint32LessThan(instance_type, FIRST_NONSTRING_TYPE);
    GOTO_IF(is_string, runtime);
  }

  // Indexed and generic types that could be a descriptor struct have to
  // check for {ret} being a descriptor, and load its JS wrapper if so.
  if (v8_flags.wasm_merged_descriptors && can_be_descriptor) {
    if (!must_be_descriptor) {
      GOTO_IF_NOT(__ Word32Equal(instance_type, WASM_CUSTOM_MAP_TYPE), done,
                  ret);
    }
    // At this point, it's guaranteed that {ret} is a WasmCustomMap.
    V<HeapObject> maybe_wrapper = __ Load(ret, LoadOp::Kind::TaggedBase(),
                                          MemoryRepresentation::TaggedPointer(),
                                          offsetof(WasmCustomMap, js_wrapper_));
    // The wrapper is lazily created on first use.
    V<Word32> no_wrapper = __ TaggedEqual(
        maybe_wrapper, __ template LoadRoot<RootIndex::kNullValue>());
    GOTO_IF(UNLIKELY(no_wrapper), runtime);
    GOTO(done, maybe_wrapper);
  } else {
    GOTO(done, ret);
  }

  BIND(runtime);
  GOTO(done, __ WasmCallRuntime(__ phase_zone(), Runtime::kWasmWasmToJSObject,
                                {ret}, __ NoContextConstant()));

  BIND(done, result);
  return result;
}

template <typename Assembler>
void WasmWrapperTSGraphBuilder<Assembler>::BuildCallWasmFromWrapper(
    Zone* zone, const wasm::CanonicalSig* sig, V<Word32> callee,
    const base::Vector<OpIndex> args, base::Vector<OpIndex> returns,
    OptionalV<LazyFrameState> frame_state,
    compiler::LazyDeoptOnThrow lazy_deopt_on_throw) {
  const bool needs_frame_state = frame_state.valid();

  // If we have a current_catch_block() there is a catch handler, the reduction
  // was triggered from AssembleOutputGraphCheckException, and we don't need to
  // lazy-deoptimize. Otherwise we use the LazyDeoptOnThrow value from the call
  // descriptor of the Call we are inlining.
  DCHECK_IMPLIES(lazy_deopt_on_throw, !__ current_catch_block());
  const TSCallDescriptor* descriptor = TSCallDescriptor::Create(
      compiler::GetWasmCallDescriptor(
          __ graph_zone(), sig, compiler::WasmCallKind::kWasmIndirectFunction,
          needs_frame_state),
      compiler::CanThrow{true}, lazy_deopt_on_throw, __ graph_zone());

  OpIndex call = __ Call(callee, frame_state, base::VectorOf(args), descriptor,
                         OpEffects().CanCallAnything());

  if (sig->return_count() == 1) {
    returns[0] = call;
  } else if (sig->return_count() > 1) {
    for (uint32_t i = 0; i < sig->return_count(); i++) {
      CanonicalValueType type = sig->GetReturn(i);
      returns[i] = __ Projection(call, i, this->RepresentationFor(type));
    }
  }
}

template <typename Assembler>
auto WasmWrapperTSGraphBuilder<Assembler>::ConvertWasmResultsToJS(
    base::Vector<OpIndex> returns, V<Context> js_context) -> V<Object> {
  if (sig_->return_count() == 0) {
    return __ template LoadRoot<RootIndex::kUndefinedValue>();
  } else if (sig_->return_count() == 1) {
    return ToJS(returns[0], sig_->GetReturn(), js_context);
  } else {
    // We currently cannot inline Wasm functions with multi-return.
    DCHECK(!is_inlining_into_js_);
    int32_t return_count = static_cast<int32_t>(sig_->return_count());
    V<Smi> size = __ SmiConstant(Smi::FromInt(return_count));

    V<Object> jsval = BuildCallAllocateJSArray(size, js_context);

    V<FixedArray> fixed_array = __ Load(jsval, LoadOp::Kind::TaggedBase(),
                                        MemoryRepresentation::TaggedPointer(),
                                        offsetof(JSObject, elements_));

    for (int i = 0; i < return_count; ++i) {
      V<Object> value = ToJS(returns[i], sig_->GetReturn(i), js_context);
      __ StoreFixedArrayElement(fixed_array, i, value,
                                compiler::kFullWriteBarrier);
    }
    return jsval;
  }
}

template <typename Assembler>
auto WasmWrapperTSGraphBuilder<Assembler>::BuildJSToWasmWrapper(
    IndirectHandle<WasmInternalFunction> inlined_internal_function,
    V<Context> js_context, base::Vector<const OpIndex> arguments,
    OptionalV<LazyFrameState> lazy_frame_state,
    compiler::LazyDeoptOnThrow lazy_deopt_on_throw,
    OptionalV<EagerFrameState> caller_frame_state) -> V<Any> {
  // JS-to-Wasm wrappers are compiled per isolate, so they can emit
  // isolate-dependent code.
  DCHECK_NOT_NULL(__ data()->isolate());

  // All parameters are set if and only if we are inlining the wrapper.
  DCHECK_EQ(is_inlining_into_js_, !inlined_internal_function.is_null());
  DCHECK_EQ(is_inlining_into_js_, js_context.valid());
  DCHECK_EQ(is_inlining_into_js_, lazy_frame_state.valid());
  DCHECK_IMPLIES(!is_inlining_into_js_, arguments.empty());
  DCHECK_IMPLIES(!is_inlining_into_js_, !lazy_deopt_on_throw);
  // We only need a `caller_frame_state` if there actually are arguments to
  // convert.
  const int wasm_param_count = static_cast<int>(sig_->parameter_count());
  CHECK_EQ(is_inlining_into_js_ && wasm_param_count > 0,
           caller_frame_state.valid());

  __ Bind(__ NewBlock());

  V<JSFunction> js_closure = OpIndex::Invalid();
  base::SmallVector<OpIndex, 16> params(wasm_param_count);
  const int param_offset = 1;  // Skip the JS receiver.
  if (is_inlining_into_js_) {
    // We only marked this call for inlining in Turbolev if the argument counts
    // matched already there.
    // Note that the JS `CallOp` in Turboshaft contains extra arguments at the
    // end (e.g. argument count, context), see `turbolev-graph-builder.cc`,
    // hence we `CHECK_GE` here.
    CHECK_GE(arguments.size(), wasm_param_count + param_offset);

    // Prepare Param() nodes. Param() nodes can only be created once, so we
    // need to use the same nodes along all possible transformation paths.
    for (int i = 0; i < wasm_param_count; ++i) {
      params[i] = arguments[i + param_offset];
    }
  } else {
    // Create the js_closure and js_context parameters.
    js_closure = __ template Parameter<JSFunction>(
        compiler::Linkage::kJSCallClosureParamIndex);
    js_context = __ template Parameter<Context>(
        compiler::Linkage::GetJSCallContextParamIndex(wasm_param_count + 1));

    // Prepare Param() nodes.
    for (int i = 0; i < wasm_param_count; ++i) {
      params[i] = __ template Parameter<Object>(i + param_offset);
    }
  }

  if (!IsJSCompatibleSignature(sig_)) {
    // Throw a TypeError. Use the js_context of the calling JavaScript
    // function (passed as a parameter), such that the generated code is
    // js_context independent.
    __ WasmCallRuntime(__ phase_zone(), Runtime::kWasmThrowJSTypeError, {},
                       js_context);
    __ Unreachable();
    return OpIndex::Invalid();
  }

  // For standalone wrappers (shared across all exported functions with the same
  // signature), resolve `WasmInternalFunction` through `js_closure`
  // (`js_closure -> SharedFunctionInfo -> WasmExportedFunctionData ->
  // WasmInternalFunction`) before converting JS parameters. Emitting this
  // dependent load chain (including the `TrustedPointerTable` lookup) before
  // parameter conversion lets its latency overlap with conversion work while
  // keeping only a single `internal` pointer live across conversion builtin
  // calls (whereas hoisting `(target, implicit_arg)` would spill two values per
  // builtin call). All loaded fields are write-once, so hoisting across user JS
  // (`valueOf` / `toString`) is safe.
  OptionalV<WasmInternalFunction> internal;
  if (!is_inlining_into_js_) {
    DCHECK(js_closure.valid());
    V<SharedFunctionInfo> sfi = LoadSharedFunctionInfo(js_closure);
    V<WasmFunctionData> function_data = __ template LoadTrustedPointer<
        kWasmExportedFunctionDataTrustedPointerTag>(
        sfi, LoadOp::Kind::TaggedBase().Immutable(),
        offsetof(SharedFunctionInfo, trusted_function_data_));
    internal = V<WasmInternalFunction>::Cast(__ LoadProtectedPointerField(
        function_data, LoadOp::Kind::TaggedBase().Immutable(),
        offsetof(WasmFunctionData, protected_internal_)));
  }

  // Convert JS parameters to Wasm values.
  const int args_count = wasm_param_count + /* instance_data */ 1;
  base::SmallVector<OpIndex, 16> args(args_count);
  for (int i = 0; i < wasm_param_count; ++i) {
    OptionalOpIndex arg =
        FromJS(params[i], js_context, sig_->GetParam(i), caller_frame_state);
    if (!arg.has_value()) {
      DCHECK(__ generating_unreachable_operations());
      return OpIndex::Invalid();
    }
    args[i + 1] = arg.value();
  }

  // Inline the Wasm function body, if possible.
  base::SmallVector<OpIndex, 1> returns(sig_->return_count());
  compiler::turboshaft::WasmBodyInliningResult inlining_result;
  if constexpr (requires { &Assembler::TryInlineWasmBody; }) {
    if (inlined_function_data_.has_value()) {
      CHECK(v8_flags.wasm_in_js_inlining_body);
      args[0] = __ WasmInstanceData();
      inlining_result = __ TryInlineWasmBody(
          inlined_function_data_.value(), VectorOf(args), lazy_deopt_on_throw);
      // If the body inlining traps unconditionally (e.g., due to an
      // unreachable) no need to produce/convert a result.
      if (__ generating_unreachable_operations()) {
        DCHECK(inlining_result.success);
        return OpIndex::Invalid();
      } else if (inlining_result.result.valid()) {
        DCHECK(inlining_result.success);
        DCHECK_EQ(returns.size(), 1);
        returns[0] = inlining_result.result.value();
      }
    }
  }

  // If the Wasm function was not inlined, we need to call it. Even when we
  // don't inline the Wasm body, we may be inlining the wrapper. In that case,
  // the target Wasm function is statically known, so we can bake in its call
  // target and `implicit_arg` as constants instead of loading them through the
  // JS closure at runtime.
  if (!inlining_result.success) {
    DCHECK_EQ(is_inlining_into_js_, !internal.has_value());
    auto [target, implicit_arg] =
        is_inlining_into_js_
            ? this->BuildFunctionTargetAndImplicitArg(inlined_internal_function)
            : this->BuildFunctionTargetAndImplicitArg(internal.value());
    args[0] = implicit_arg;
    BuildCallWasmFromWrapper(__ phase_zone(), sig_, target, VectorOf(args),
                             base::VectorOf(returns), lazy_frame_state,
                             lazy_deopt_on_throw);
  }

  // In either case (Wasm body was inlined or not), we need to convert the
  // result(s) to JavaScript value(s).
  return ConvertWasmResultsToJS(base::VectorOf(returns), js_context);
}

template <typename Assembler>
void WasmWrapperTSGraphBuilder<Assembler>::BuildJSToWasmWrapper() {
  DCHECK(!is_inlining_into_js_);
  V<Any> result = BuildJSToWasmWrapper({}, OpIndex::Invalid(), {}, {},
                                       compiler::LazyDeoptOnThrow{false},
                                       OpIndex::Invalid());
  if (result.valid()) {  // Invalid signature.
    __ Return(result);
  }
}

template <typename Assembler>
void WasmWrapperTSGraphBuilder<Assembler>::BuildWasmToJSWrapper(
    wasm::ImportCallKind kind, int expected_arity, wasm::Suspend suspend) {
  // Wasm-to-JS wrappers need to be isolate-independent (as of now).
  DCHECK_NULL(__ data()->isolate());
  int wasm_count = static_cast<int>(sig_->parameter_count());

  __ Bind(__ NewBlock());
  base::SmallVector<OpIndex, 16> wasm_params(wasm_count);
  V<WasmImportData> ref = __ template Parameter<WasmImportData>(0);
  for (int i = 0; i < wasm_count; ++i) {
    RegisterRepresentation rep = this->RepresentationFor(sig_->GetParam(i));
    wasm_params[i] = (__ Parameter(1 + i, rep));
  }

  V<Context> native_context = __ Load(
      ref, LoadOp::Kind::TaggedBase(), MemoryRepresentation::TaggedPointer(),
      offsetof(WasmImportData, native_context_));

  if (kind == wasm::ImportCallKind::kRuntimeTypeError) {
    // =======================================================================
    // === Runtime TypeError =================================================
    // =======================================================================
    __ WasmCallRuntime(this->zone_, Runtime::kWasmThrowJSTypeError, {},
                       native_context);
    __ Unreachable();
    return;
  }

  auto [old_sp, old_limit] = this->BuildSwitchToTheCentralStackIfNeeded();
  OpIndex suspender = OpIndex::Invalid();
  if (suspend == wasm::kSuspend) {
    suspender =
        __ template LoadIsolateField<IsolateFieldId::kActiveSuspender>();

    if (v8_flags.stress_wasm_stack_switching) {
      V<Word32> for_stress_testing = __ TaggedEqual(
          __ LoadTaggedField(suspender, offsetof(WasmSuspenderObject, resume_)),
          __ template LoadRoot<RootIndex::kUndefinedValue>());
      IF (for_stress_testing) {
        __ WasmCallRuntime(__ phase_zone(), Runtime::kThrowWasmJSPISuspendError,
                           {}, native_context);
        __ Unreachable();
      }
    }

    // If {old_sp} is null, it must be that we were on the central stack
    // before entering the wasm-to-js wrapper, which means that there are JS
    // frames in the current suspender. JS frames cannot be suspended, so
    // trap.
    OpIndex active_stack_has_js_frames = __ WordPtrEqual(0, old_sp);
    IF (active_stack_has_js_frames) {
      __ WasmCallRuntime(__ phase_zone(), Runtime::kThrowWasmJSPISuspendError,
                         {}, native_context);
      __ Unreachable();
    }
    if (v8_flags.wasm_wasmfx) {
      // Also check that potential inactive WasmFX stacks don't contain host
      // frames.
      OpIndex isolate = __ IsolateField(IsolateFieldId::kIsolateAddress);
      auto sig = FixedSizeSignature<MachineType>::Returns(MachineType::Int32())
                     .Params(MachineType::Pointer());
      OpIndex has_js_frames = __ CallC(
          &sig, ExternalReference::wasm_suspender_has_js_frames(), {isolate});
      IF (has_js_frames) {
        __ WasmCallRuntime(__ phase_zone(), Runtime::kThrowWasmJSPISuspendError,
                           {}, native_context);
        __ Unreachable();
      }
    }
  }

  int pushed_count = std::max(expected_arity, wasm_count);
  // Check that the central stack has enough space for the outgoing parameters
  // when they exceed the deoptimization stack limit slack (otherwise the JS
  // callee's entry stack check is sufficient).
  if (static_cast<int64_t>(pushed_count + 1) * kSystemPointerSize >
      kStackLimitSlackForDeoptimizationInBytes) {
    V<WordPtr> stack_limit =
        __ template LoadIsolateField<IsolateFieldId::kRealJsLimit>();
    IF_NOT (LIKELY(__ StackPointerGreaterThan(stack_limit,
                                              StackCheckKind::kWasm))) {
      __ WasmCallRuntime(__ phase_zone(), Runtime::kThrowStackOverflow, {},
                         native_context);
      __ Unreachable();
    }
  }

  V<Undefined> undefined_node =
      __ template LoadRoot<RootIndex::kUndefinedValue>();
  // 5 extra arguments: receiver, new target, arg count, dispatch handle and
  // context.
  bool has_dispatch_handle = kind == wasm::ImportCallKind::kUseCallBuiltin
                                 ? false
                                 : V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE_BOOL;
  base::SmallVector<OpIndex, 16> args(pushed_count + 4 +
                                      (has_dispatch_handle ? 1 : 0));
  SBXCHECK_LT(
      args.size(),
      std::numeric_limits<
          decltype(compiler::turboshaft::Operation::input_count)>::max());
  // Position of the first wasm argument in the JS arguments.
  int pos = kind == wasm::ImportCallKind::kUseCallBuiltin ? 3 : 1;
  pos = AddArgumentNodes(base::VectorOf(args), pos, wasm_params, sig_,
                         native_context);
  for (int i = wasm_count; i < expected_arity; ++i) {
    args[pos++] = undefined_node;
  }

  V<JSFunction> callable_node = __ Load(ref, LoadOp::Kind::TaggedBase(),
                                        MemoryRepresentation::TaggedPointer(),
                                        offsetof(WasmImportData, callable_));
  OpIndex call = OpIndex::Invalid();
  switch (kind) {
    // =======================================================================
    // === JS Functions ======================================================
    // =======================================================================
    case wasm::ImportCallKind::kJSFunctionUndefinedReceiver:
    case wasm::ImportCallKind::kJSFunctionSameRealmReceiver:
    case wasm::ImportCallKind::kJSFunctionCrossRealmReceiver: {
      auto call_descriptor = compiler::Linkage::GetJSCallDescriptor(
          __ graph_zone(), false, pushed_count + 1,
          JSParameterCount(expected_arity), CallDescriptor::kNoFlags);
      const TSCallDescriptor* ts_call_descriptor = TSCallDescriptor::Create(
          call_descriptor, compiler::CanThrow{true},
          compiler::LazyDeoptOnThrow{false}, __ graph_zone());

      V<Context> callee_context = LoadContextFromJSFunction(callable_node);
      args[0] = BuildReceiverNode(kind, native_context, callee_context,
                                  undefined_node);
      DCHECK_EQ(pos, pushed_count + 1);
      args[pos++] = undefined_node;  // new target
      args[pos++] =
          __ Word32Constant(JSParameterCount(wasm_count));  // argument count
#ifdef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
      args[pos++] = __ Word32Constant(kPlaceholderDispatchHandle.value());
#endif
      args[pos++] = callee_context;
      call = __ Call(callable_node, OpIndex::Invalid(), base::VectorOf(args),
                     ts_call_descriptor);
      break;
    }
    // =======================================================================
    // === General case of unknown callable ==================================
    // =======================================================================
    case wasm::ImportCallKind::kUseCallBuiltin: {
      DCHECK_EQ(expected_arity, wasm_count);
      OpIndex target =
          this->GetBuiltinPointerTarget(Builtin::kCall_ReceiverIsAny);
      args[0] = callable_node;
      args[1] =
          __ Word32Constant(JSParameterCount(wasm_count));  // argument count
      args[2] = undefined_node;                             // receiver

      auto call_descriptor = compiler::Linkage::GetStubCallDescriptor(
          __ graph_zone(), CallTrampolineDescriptor{}, wasm_count + 1,
          CallDescriptor::kNoFlags, Operator::kNoProperties,
          StubCallMode::kCallBuiltinPointer);
      const TSCallDescriptor* ts_call_descriptor = TSCallDescriptor::Create(
          call_descriptor, compiler::CanThrow{true},
          compiler::LazyDeoptOnThrow{false}, __ graph_zone());

      // The native_context is sufficient here, because all kind of callables
      // which depend on the context provide their own context. The context
      // here is only needed if the target is a constructor to throw a
      // TypeError, if the target is a native function, or if the target is a
      // callable JSObject, which can only be constructed by the runtime.
      args[pos++] = native_context;
      call = __ Call(target, OpIndex::Invalid(), base::VectorOf(args),
                     ts_call_descriptor);
      break;
    }
    default:
      UNIMPLEMENTED();
  }

  DCHECK(call.valid());

  if (suspend == wasm::kSuspend) {
    DCHECK_IMPLIES(!suspender.valid(), __ generating_unreachable_operations());
    call = BuildSuspend(call, ref, suspender, &old_sp, old_limit);
  }

  // Convert the return value(s) back.
  OpIndex val;
  base::SmallVector<OpIndex, 8> wasm_values;
  if (sig_->return_count() == 0) {
    val = __ Word32Constant(0);
  } else if (sig_->return_count() == 1) {
    OptionalOpIndex from_js_val =
        FromJS(call, native_context, sig_->GetReturn());
    if (!from_js_val.has_value()) return;
    val = from_js_val.value();
  } else {
    V<FixedArray> fixed_array =
        BuildMultiReturnFixedArrayFromIterable(call, native_context);
    wasm_values.resize(sig_->return_count());
    for (unsigned i = 0; i < sig_->return_count(); ++i) {
      OptionalOpIndex from_js_val =
          FromJS(__ LoadFixedArrayElement(fixed_array, i), native_context,
                 sig_->GetReturn(i));
      if (!from_js_val.has_value()) {
        DCHECK(__ generating_unreachable_operations());
        return;
      }
      wasm_values[i] = from_js_val.value();
    }
  }

  this->BuildSwitchBackFromCentralStack(old_sp, old_limit);
  if (sig_->return_count() <= 1) {
    __ Return(val);
  } else {
    __ Return(__ Word32Constant(0), base::VectorOf(wasm_values));
  }
}

template <typename Assembler>
void WasmWrapperTSGraphBuilder<Assembler>::BuildWasmStackEntryWrapper() {
  __ Bind(__ NewBlock());
  V<WordPtr> stack_metadata = __ template Parameter<WordPtr>(0);
  V<WordPtr> arg_buffer = __ template Parameter<WordPtr>(1);
  V<WasmFuncRef> func_ref =
      __ Load(stack_metadata, LoadOp::Kind::RawAligned(),
              MemoryRepresentation::UncompressedTaggedPointer(),
              wasm::StackMemory::func_ref_offset());
  // A a shared wasm object could flow here, but we don't need to mark it as
  // shared for TSAN purposes, because we already did so when it flowed into JS.
  AbortIfNot(
      __ HasInstanceType(func_ref, WASM_FUNC_REF_TYPE, SharedFlag{false}),
      AbortReason::kUnexpectedInstanceType);
  auto [target, instance] = this->BuildFunctionTargetAndImplicitArg(
      this->LoadInternalFunctionFromFuncRef(
          func_ref, LoadOp::Kind::TaggedBase().Immutable()));

  base::Vector<OpIndex> args =
      __ phase_zone()->template AllocateVector<OpIndex>(
          1 + sig_->parameter_count());
  args[0] = instance;
  // Unpack continuation params.
  IterateWasmFXArgBuffer(sig_->parameters(), [&](size_t index, int offset) {
    CanonicalValueType type = sig_->GetParam(index);
    // On-stack refs are uncompressed.
    MemoryRepresentation rep =
        type.is_ref()
            ? MemoryRepresentation::AnyUncompressedTagged()
            : MemoryRepresentation::FromMachineType(type.machine_type());
    args[index + 1] = __ LoadOffHeap(arg_buffer, offset, rep);
  });

  base::Vector<OpIndex> returns =
      __ phase_zone()->template AllocateVector<OpIndex>(sig_->return_count());
  BuildCallWasmFromWrapper(__ phase_zone(), sig_, target, args, returns, {},
                           compiler::LazyDeoptOnThrow{false});

  auto [size, alignment] = GetBufferSizeAndAlignmentFor(sig_->returns());
  // The stack is not freed immediately on return, so the pointer stays valid
  // until its use in the parent stack.
  OpIndex result_buffer =
      __ StackSlot(size, std::max(2 * kSystemPointerSize, alignment));
  IterateWasmFXArgBuffer(sig_->returns(), [&](size_t index, int offset) {
    CanonicalValueType type = sig_->GetReturn(index);
    // On-stack refs are uncompressed.
    MemoryRepresentation rep =
        type.is_ref()
            ? MemoryRepresentation::AnyUncompressedTagged()
            : MemoryRepresentation::FromMachineType(type.machine_type());
    __ StoreOffHeap(result_buffer, returns[index], rep, offset);
  });

  CallBuiltin<WasmFXReturnDescriptor>(Builtin::kWasmFXReturn,
                                      Operator::kNoProperties, result_buffer);
  __ Unreachable();
}

template <typename Assembler>
void WasmWrapperTSGraphBuilder<Assembler>::BuildCapiCallWrapper() {
  __ Bind(__ NewBlock());
  V<WasmImportData> import_data = __ template Parameter<WasmImportData>(0);
  // Wasm parameters.
  DCHECK_LE(sig_->parameter_count(), wasm::kV8MaxWasmFunctionParams);
  base::SmallVector<OpIndex, 8> wasm_params;
  for (int i = 0; i < static_cast<int>(sig_->parameter_count()); ++i) {
    wasm_params.push_back(
        __ Parameter(i + 1, this->RepresentationFor(sig_->GetParam(i))));
  }
  // Store arguments on our stack, then align the stack for calling to C.
  int param_bytes = 0;
  for (CanonicalValueType type : sig_->parameters()) {
    param_bytes += type.value_kind_full_size();
  }
  int return_bytes = 0;
  for (CanonicalValueType type : sig_->returns()) {
    return_bytes += type.value_kind_full_size();
  }

  int stack_slot_bytes = std::max(param_bytes, return_bytes);
  OpIndex values = stack_slot_bytes == 0
                       ? __ IntPtrConstant(0)
                       : __ StackSlot(stack_slot_bytes, kDoubleAlignment);

  int offset = 0;
  for (size_t i = 0; i < sig_->parameter_count(); ++i) {
    CanonicalValueType type = sig_->GetParam(i);
    SafeStore(offset, type, values, wasm_params[i]);
    offset += type.value_kind_full_size();
  }

  V<Object> function_node =
      __ LoadTaggedField(import_data, offsetof(WasmImportData, callable_));
  V<HeapObject> shared = LoadSharedFunctionInfo(function_node);
  // This loads WasmCapiFunctionData through the in-sandbox callable->shared
  // chain without checking that its signature matches import_data->sig() /
  // sig_, which is fine because it is only used by standalone C-API (wee8).
  V<WasmCapiFunctionData> function_data =
      __ template LoadTrustedPointer<kWasmCapiFunctionDataTrustedPointerTag>(
          shared, LoadOp::Kind::TaggedBase(),
          offsetof(SharedFunctionInfo, trusted_function_data_));
  V<Object> host_data_foreign = __ LoadTaggedField(
      function_data, offsetof(WasmCapiFunctionData, embedder_data_));

  V<WordPtr> c_entry_fp = __ IsolateField(IsolateFieldId::kCEntryFP);
  OpIndex fp_value = __ FramePointer();
  __ Store(c_entry_fp, fp_value, StoreOp::Kind::RawAligned(),
           MemoryRepresentation::UintPtr(), compiler::kNoWriteBarrier);

  LoadOp::Kind callback_load_kind = LoadOp::Kind::TaggedBase().Immutable();
  callback_load_kind.maybe_unaligned =
      !SupportedOperations::IsUnalignedLoadSupported(
          MemoryRepresentation::UintPtr());
  V<WordPtr> callback = __ Load(function_data, callback_load_kind,
                                MemoryRepresentation::UintPtr(),
                                offsetof(WasmCapiFunctionData, callback_));

  // Parameters: Address host_data_foreign, Address arguments.
  auto host_sig =
      FixedSizeSignature<MachineType>::Returns(MachineType::Pointer())
          .Params(MachineType::AnyTagged(), MachineType::Pointer());
  OpIndex return_value =
      __ CallC(&host_sig, callback, {host_data_foreign, values});

  IF_NOT (__ WordPtrEqual(return_value, 0)) {
    WasmRethrowExplicitContextDescriptor interface_descriptor;
    auto call_descriptor = compiler::Linkage::GetStubCallDescriptor(
        __ graph_zone(), interface_descriptor,
        WasmRethrowExplicitContextDescriptor::GetStackParameterCount(),
        CallDescriptor::kNoFlags, Operator::kNoProperties,
        StubCallMode::kCallBuiltinPointer);
    const TSCallDescriptor* ts_call_descriptor = TSCallDescriptor::Create(
        call_descriptor, compiler::CanThrow{true},
        compiler::LazyDeoptOnThrow{false}, __ graph_zone());
    OpIndex rethrow_call_target =
        GetTargetForBuiltinCall(Builtin::kWasmRethrowExplicitContext);
    V<Context> context = __ Load(import_data, LoadOp::Kind::TaggedBase(),
                                 MemoryRepresentation::TaggedPointer(),
                                 offsetof(WasmImportData, native_context_));
    __ Call(rethrow_call_target, {return_value, context}, ts_call_descriptor);
    __ Unreachable();
  }

  DCHECK_LE(sig_->return_count(), wasm::kV8MaxWasmFunctionReturns);
  size_t return_count = sig_->return_count();
  if (return_count == 0) {
    __ Return(__ Word32Constant(0));
  } else {
    base::SmallVector<OpIndex, 8> returns(return_count);
    offset = 0;
    for (size_t i = 0; i < return_count; ++i) {
      CanonicalValueType type = sig_->GetReturn(i);
      OpIndex val = SafeLoad(values, offset, type);
      returns[i] = val;
      offset += type.value_kind_full_size();
    }
    __ Return(__ Word32Constant(0), base::VectorOf(returns));
  }
}

template <typename Assembler>
void WasmWrapperTSGraphBuilder<Assembler>::BuildCWasmEntryWrapper() {
  __ Bind(__ NewBlock());

  V<Word32> code_entry =
      __ template Parameter<Word32>(wasm::CWasmEntryParameters::kCodeEntry);
  V<WasmInstanceObject> object_ref = __ template Parameter<WasmInstanceObject>(
      wasm::CWasmEntryParameters::kObjectRef);
  V<WordPtr> arg_buffer = __ template Parameter<WordPtr>(
      wasm::CWasmEntryParameters::kArgumentsBuffer);
  V<WordPtr> c_entry_fp =
      __ template Parameter<WordPtr>(wasm::CWasmEntryParameters::kCEntryFp);

  V<WordPtr> fp_value = __ FramePointer();
  __ Store(fp_value, c_entry_fp, StoreOp::Kind::RawAligned(),
           MemoryRepresentation::UintPtr(), compiler::kNoWriteBarrier,
           TypedFrameConstants::kFirstPushedFrameValueOffset);

  size_t wasm_arg_count = sig_->parameter_count();
  base::SmallVector<OpIndex, 16> args(wasm_arg_count + 1);  // +1 for instance.

  size_t pos = 0;
  V<WasmTrustedInstanceData> instance_data =
      __ template LoadTrustedPointer<kWasmTrustedInstanceDataTrustedPointerTag>(
          object_ref, LoadOp::Kind::TaggedBase().Immutable(),
          offsetof(WasmInstanceObject, trusted_data_));
  args[pos++] = instance_data;

  int offset = 0;
  for (CanonicalValueType type : sig_->parameters()) {
    args[pos++] = SafeLoad(arg_buffer, offset, type);
    offset += type.value_kind_full_size();
  }

  const TSCallDescriptor* descriptor = TSCallDescriptor::Create(
      compiler::GetWasmCallDescriptor(
          __ graph_zone(), sig_, compiler::WasmCallKind::kWasmIndirectFunction,
          false),
      compiler::CanThrow{true}, compiler::LazyDeoptOnThrow{false},
      __ graph_zone());

  Block* catch_block = __ NewBlock();
  OpIndex call;
  {
    typename Assembler::CatchScope scope(Asm(), catch_block);
    OptionalV<LazyFrameState> frame_state =
        OptionalV<LazyFrameState>::Nullopt();
    call = __ Call(code_entry, frame_state, base::VectorOf(args), descriptor,
                   OpEffects().CanCallAnything());
  }

  // Handle success: store the return value(s).
  size_t return_count = sig_->return_count();
  if (return_count == 1) {
    SafeStore(0, sig_->GetReturn(), arg_buffer, call);
  } else if (return_count > 1) {
    offset = 0;
    for (size_t i = 0; i < return_count; ++i) {
      CanonicalValueType type = sig_->GetReturn(i);
      OpIndex val = __ Projection(call, i, this->RepresentationFor(type));
      SafeStore(offset, type, arg_buffer, val);
      offset += type.value_kind_full_size();
    }
  }
  __ Return(__ IntPtrConstant(0));

  __ Bind(catch_block);
  V<Object> exception = __ CatchBlockBegin();
  __ Return(exception);
}

template <typename Assembler>
void WasmWrapperTSGraphBuilder<Assembler>::BuildJSFastApiCallWrapper(
    DirectHandle<JSReceiver> callable) {
  __ Bind(__ NewBlock());

  V<WasmImportData> import_data = __ template Parameter<WasmImportData>(0);
  base::SmallVector<OpIndex, 16> wasm_params;
  for (size_t i = 0; i < sig_->parameter_count(); ++i) {
    wasm_params.push_back(__ Parameter(
        static_cast<int>(i + 1), this->RepresentationFor(sig_->GetParam(i))));
  }

  V<NativeContext> native_context = __ template LoadTaggedField<NativeContext>(
      import_data, offsetof(WasmImportData, native_context_));

  V<WordPtr> context_address = __ IsolateField(IsolateFieldId::kContext);
  __ StoreOffHeap(context_address,
                  __ BitcastHeapObjectToWordPtr(native_context),
                  MemoryRepresentation::UintPtr());

  Tagged<JSFunction> target;
  V<JSFunction> target_node;
  V<Object> receiver_node;
  V<JSReceiver> callable_node = __ template LoadTaggedField<JSReceiver>(
      import_data, offsetof(WasmImportData, callable_));

  if (IsJSBoundFunction(*callable)) {
    target = Cast<JSFunction>(
        Cast<JSBoundFunction>(callable)->bound_target_function());
    target_node = __ template LoadTaggedField<JSFunction>(
        callable_node, offsetof(JSBoundFunction, bound_target_function_));
    receiver_node = __ LoadTaggedField(callable_node,
                                       offsetof(JSBoundFunction, bound_this_));
  } else {
    target = Cast<JSFunction>(*callable);
    target_node = V<JSFunction>::Cast(callable_node);
    receiver_node = __ template LoadRoot<RootIndex::kUndefinedValue>();
  }

  Tagged<SharedFunctionInfo> shared = target->shared();
  Tagged<FunctionTemplateInfo> api_func_data = shared->api_func_data();
  // !!! Warning !!! This relies on the preceding logic to validate that this
  // overload matches the expected signature, which is generally unsafe in the
  // sandbox attacker model.
  CHECK(v8_flags.wasm_unsafe_fast_api_wrapper);
  const CFunctionWithSignature c_function = api_func_data->GetCFunction(0);

#ifdef V8_USE_SIMULATOR_WITH_GENERIC_C_CALLS
  Address c_functions[] = {c_function.address};
  const v8::CFunctionInfo* const c_signatures[] = {c_function.signature};
  Isolate::Current()->simulator_data()->RegisterFunctionsAndSignatures(
      c_functions, c_signatures, 1);
#endif  //  V8_USE_SIMULATOR_WITH_GENERIC_C_CALLS

  V<SharedFunctionInfo> shared_function_info =
      LoadSharedFunctionInfo(target_node);
  V<FunctionTemplateInfo> function_template_info =
      __ template LoadTaggedField<FunctionTemplateInfo>(
          shared_function_info,
          offsetof(SharedFunctionInfo, untrusted_function_data_));

  V<Object> api_data_argument = __ LoadTaggedField(
      function_template_info, offsetof(FunctionTemplateInfo, callback_data_));

  compiler::FastApiCallFunction call_function{c_function.address,
                                              c_function.signature};

  auto [old_sp, old_limit] = this->BuildSwitchToTheCentralStackIfNeeded();

  base::SmallVector<OpIndex, 16> args;
  for (unsigned i = 0; i < c_function.signature->ArgumentCount(); ++i) {
    if (i == 0) {
      args.push_back(receiver_node);
    } else {
      args.push_back(wasm_params[i - 1]);
    }
  }

  const compiler::turboshaft::FastApiCallParameters* params =
      compiler::turboshaft::FastApiCallParameters::Create(
          call_function, FeedbackSource(), __ graph_zone());

  // It doesn't really matter what we put into {out_reps}, because we have the
  // FastApiCallLoweringReducer in the assembler stack, and it lowers the node
  // on the fly while ignoring the {out_reps} parameter.
  base::SmallVector<RegisterRepresentation, 2> out_reps;
  out_reps.push_back(RegisterRepresentation::Word32());
  CTypeInfo return_type = c_function.signature->ReturnInfo();
  out_reps.push_back(RegisterRepresentation::FromCTypeInfo(
      return_type, params->c_signature()->GetInt64Representation()));

  V<Tuple<Word32, Any>> fast_call_result =
      __ FastApiCall(OpIndex::Invalid(), OptionalV<EagerFrameState>::Nullopt(),
                     api_data_argument, native_context, base::VectorOf(args),
                     params, base::VectorOf(out_reps));

  // Projection<0> indicates parameter conversion errors. For Wasm, we only
  // choose to use Fast API Calls when parameter conversion cannot fail, so
  // we don't need to check for that here.
  if (v8_flags.debug_code) {
    V<Word32> success = __ template Projection<0>(fast_call_result);
    uint32_t kFailure = compiler::turboshaft::FastApiCallOp::kFailureValue;
    IF (UNLIKELY(__ Word32Equal(success, kFailure))) {
      __ Unreachable();
    }
  }

  OpIndex value = __ template Projection<1>(fast_call_result, out_reps.back());

  this->BuildSwitchBackFromCentralStack(old_sp, old_limit);
  __ Return(value);
}

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft

#endif  // V8_COMPILER_TURBOSHAFT_WASM_WRAPPERS_INL_H_

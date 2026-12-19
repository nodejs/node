// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/function-compiler.h"

#include <optional>

#include "src/compiler/turboshaft/wasm-turboshaft-compiler.h"
#include "src/compiler/wasm-compiler.h"
#include "src/handles/handles-inl.h"
#include "src/logging/counters-scopes.h"
#include "src/logging/log.h"
#include "src/objects/code-inl.h"
#include "src/wasm/baseline/liftoff-compiler.h"
#include "src/wasm/compilation-environment-inl.h"
#include "src/wasm/turboshaft-graph-interface.h"
#include "src/wasm/wasm-code-manager.h"
#include "src/wasm/wasm-debug.h"
#include "src/wasm/wasm-engine.h"
#include "src/wasm/wasm-export-wrapper-cache.h"
#include "src/wasm/wasm-objects.h"

namespace v8::internal::wasm {

WasmCompilationResult WasmCompilationUnit::ExecuteCompilation(
    CompilationEnv* env, const WireBytesStorage* wire_bytes_storage,
    DelayedCounterUpdates* counter_updates, WasmDetectedFeatures* detected,
    LiftoffCompilationContext* liftoff_context) {
  DCHECK_GE(func_index_, static_cast<int>(env->module->num_imported_functions));
  const WasmFunction* func = &env->module->functions[func_index_];
  base::Vector<const uint8_t> code = wire_bytes_storage->GetCode(func->code);
  wasm::FunctionBody func_body{func->sig, func->code.offset(), code.begin(),
                               code.end()};

  base::ElapsedTimer compile_timer;
  if (base::TimeTicks::IsHighResolution()) compile_timer.Start();

  if (v8_flags.trace_wasm_compiler) {
    PrintF("Compiling wasm function %d with %s\n", func_index_,
           ExecutionTierToString(tier_));
  }

  // When we compile functions while streaming a module, we let the compile
  // task also take care of validation. See {DecodeWasmModule} for an overview.
  // In the rare case when we create both a Liftoff and a Turbofan compilation
  // task up front, we currently validate twice; this is not expected to occur
  // in production.
  if (validation_ == kMustValidate) {
    Zone validation_zone{GetWasmEngine()->allocator(), ZONE_NAME};
    FunctionBodyHints hints;
    if (ValidateFunctionBody(&validation_zone, env->enabled_features,
                             env->module, detected, func_body, &hints)
            .failed()) {
      return {.bailout_reason = kDecodeError};
    }
    func->set_hints(hints);
  }

  WasmCompilationResult result;
  int defined_index = defined_function_index(env->module, func_index_);

  switch (tier_) {
    case ExecutionTier::kNone:
#if V8_ENABLE_DRUMBRAKE
    case ExecutionTier::kInterpreter:
#endif  // V8_ENABLE_DRUMBRAKE
      UNREACHABLE();

    case ExecutionTier::kLiftoff: {
      // The --wasm-tier-mask-for-testing flag can force functions to be
      // compiled with TurboFan, and the --wasm-debug-mask-for-testing can force
      // them to be compiled for debugging, see documentation.
      // Tiering is not supported when we are generating compilation hints.
      bool try_liftoff = true;
      if (V8_UNLIKELY(v8_flags.wasm_tier_mask_for_testing != 0 &&
                      !v8_flags.wasm_generate_compilation_hints &&
                      !v8_flags.trace_wasm_generate_compilation_hints)) {
        bool must_use_liftoff =
            v8_flags.liftoff_only ||
            for_debugging_ != ForDebugging::kNotForDebugging;
        bool tiering_requested =
            defined_index < 32 &&
            (v8_flags.wasm_tier_mask_for_testing & (1 << defined_index));
        if (!must_use_liftoff && tiering_requested) try_liftoff = false;
      }

      if (V8_LIKELY(try_liftoff)) {
        LiftoffOptions options{.func_index = func_index_,
                               .for_debugging = for_debugging_,
                               .counter_updates = counter_updates,
                               .detected_features = detected,
                               .context = liftoff_context};
        // We do not use the debug side table, we only (optionally) pass it to
        // cover different code paths in Liftoff for testing.
        std::unique_ptr<DebugSideTable> unused_debug_sidetable;
        if (V8_UNLIKELY(defined_index < 32 &&
                        (v8_flags.wasm_debug_mask_for_testing &
                         (1 << defined_index)) != 0)) {
          options.debug_sidetable = &unused_debug_sidetable;
          if (!for_debugging_) options.for_debugging = kForDebugging;
        }
        if (v8_flags.wasm_code_coverage &&
            options.for_debugging == kNotForDebugging) {
          options.for_debugging = kForDebugging;
        }
        if (options.for_debugging == kNotForDebugging &&
            v8_flags.enable_lazy_source_positions) {
          options.generate_source_positions = false;
        }
        result = ExecuteLiftoffCompilation(env, func_body, options);
        if (result.succeeded()) break;
      } else {
        result.bailout_reason = kOtherReason;
      }

      return result;
    }
    case ExecutionTier::kTurbofan: {
#ifdef V8_ENABLE_TURBOFAN
      compiler::WasmCompilationData data(func_body);
      data.func_index = func_index_;
      data.wire_bytes_storage = wire_bytes_storage;
      data.validate_callees = validation_;
      result = compiler::turboshaft::ExecuteTurboshaftWasmCompilation(
          env, data, detected, counter_updates);
      // In exceptional cases it can happen that compilation requests for
      // debugging end up being executed by Turbofan, e.g. if Liftoff bails out
      // because of unsupported features or the --wasm-tier-mask-for-testing is
      // set. In that case we set the for_debugging field for the TurboFan
      // result to match the requested for_debugging_.
      result.for_debugging = for_debugging_;
#endif
      break;
    }
  }

  DCHECK(result.succeeded());
  counter_updates->AddIncrement(&Counters::wasm_generated_code_size,
                                result.code_desc.instr_size);
  counter_updates->AddIncrement(&Counters::wasm_reloc_size,
                                result.code_desc.reloc_size);
  counter_updates->AddIncrement(&Counters::wasm_deopt_data_size,
                                static_cast<int>(result.deopt_data.size()));

  result.func_index = func_index_;

  if (compile_timer.IsStarted()) {
    base::TimeDelta compile_time = compile_timer.Elapsed();
    if (func_body.end - func_body.start >= 100 * KB) {
      counter_updates->AddSample(
          &Counters::wasm_huge_function_size_bytes,
          static_cast<int>(func_body.end - func_body.start));
      counter_updates->AddTimedSample(
          &Counters::wasm_compile_huge_function_time, compile_time);
    }
    counter_updates->AddTimedSample(&Counters::wasm_compile_wasm_function_time,
                                    compile_time);
  }
  return result;
}

// static
void WasmCompilationUnit::CompileWasmFunction(NativeModule* native_module,
                                              WasmDetectedFeatures* detected,
                                              const WasmFunction* function,
                                              ExecutionTier tier) {
  DCHECK_LE(native_module->num_imported_functions(), function->func_index);
  DCHECK_LT(function->func_index, native_module->num_functions());
  WasmCompilationUnit unit(function->func_index, tier, kNotForDebugging,
                           kAlreadyValidated);
  CompilationEnv env = CompilationEnv::ForModule(native_module);
  WasmCompilationResult result = unit.ExecuteCompilation(
      &env, native_module->compilation_state()->GetWireBytesStorage().get(),
      native_module->counter_updates(), detected);
  if (!result.succeeded() && tier == ExecutionTier::kLiftoff &&
      !v8_flags.liftoff_only) {
    WasmCompilationUnit turbofan_unit(function->func_index,
                                      ExecutionTier::kTurbofan,
                                      kNotForDebugging, kAlreadyValidated);
    result = turbofan_unit.ExecuteCompilation(
        &env, native_module->compilation_state()->GetWireBytesStorage().get(),
        native_module->counter_updates(), detected);
  }
  if (result.succeeded()) {
    WasmCodeRefScope code_ref_scope;
    native_module->PublishCode(native_module->AddCompiledCode(result));
  } else {
    native_module->compilation_state()->SetError();
  }
}

DirectHandle<Code> CompileJSToWasmWrapper(Isolate* isolate,
                                          const CanonicalSig* sig) {
  DCHECK(!v8_flags.wasm_jitless);
#ifdef V8_ENABLE_TURBOFAN
  DirectHandle<Code> code = compiler::CompileJSToWasmWrapper(isolate, sig);
  if (isolate->IsLoggingCodeCreation()) {
    DirectHandle<String> name = isolate->factory()->NewStringFromAsciiChecked(
        WasmExportedFunction::GetDebugName(sig).get());
    PROFILE(isolate, CodeCreateEvent(LogEventListener::CodeTag::kStub,
                                     Cast<AbstractCode>(code), name));
  }
  // Install the compiled wrapper in the cache now.
  WasmExportWrapperCache::Put(isolate, sig->index(), code);
  Counters* counters = isolate->counters();
  counters->wasm_generated_code_size()->Increment(code->body_size());
  counters->wasm_reloc_size()->Increment(code->relocation_size());
  counters->wasm_compiled_export_wrapper()->Increment(1);
  return code;
#else
  UNREACHABLE();
#endif
}

}  // namespace v8::internal::wasm

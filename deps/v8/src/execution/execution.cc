// Copyright 2014 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/execution/execution.h"

#include "include/cppgc/macros.h"
#include "src/api/api-inl.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/debug/debug.h"
#include "src/execution/frames.h"
#include "src/execution/isolate-inl.h"
#include "src/execution/vm-state-inl.h"
#include "src/logging/runtime-call-stats-scope.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/wasm/code-space-access.h"
#include "src/wasm/wasm-code-manager.h"
#include "src/wasm/wasm-constants.h"
#include "src/wasm/wasm-engine-globals.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8 {
namespace internal {

namespace {

DirectHandle<Object> NormalizeReceiver(Isolate* isolate,
                                       DirectHandle<Object> receiver) {
  // Convert calls on global objects to be calls on the global
  // receiver instead to avoid having a 'this' pointer which refers
  // directly to a global object.
  if (IsJSGlobalObject(*receiver)) {
    return direct_handle(Cast<JSGlobalObject>(receiver)->global_proxy(),
                         isolate);
  }
  return receiver;
}

struct InvokeParams {
  CPPGC_STACK_ALLOCATED();

 public:
  static InvokeParams SetUpForNew(Isolate* isolate,
                                  DirectHandle<Object> constructor,
                                  DirectHandle<Object> new_target,
                                  base::Vector<const DirectHandle<Object>> args,
                                  SideEffectType side_effect_type);

  static InvokeParams SetUpForCall(
      Isolate* isolate, DirectHandle<Object> callable,
      DirectHandle<Object> receiver,
      base::Vector<const DirectHandle<Object>> args);

  static InvokeParams SetUpForTryCall(
      Isolate* isolate, DirectHandle<Object> callable,
      DirectHandle<Object> receiver,
      base::Vector<const DirectHandle<Object>> args,
      Execution::MessageHandling message_handling,
      MaybeDirectHandle<Object>* exception_out);

  static InvokeParams SetUpForRunMicrotasks(Isolate* isolate,
                                            MicrotaskQueue* microtask_queue);

  static InvokeParams SetUpForBuiltin(
      Isolate* isolate, Builtin builtin,
      base::Vector<const DirectHandle<Object>> args);

  bool IsScript() const {
    if (!IsJSFunction(*target)) return false;
    auto function = Cast<JSFunction>(target);
    return function->shared()->is_script();
  }

  DirectHandle<FixedArray> GetAndResetHostDefinedOptions() {
    DCHECK(IsScript());
    DCHECK_EQ(args.size(), 1);
    auto options = Cast<FixedArray>(args[0]);
    args = {};
    return options;
  }

  DirectHandle<Object> target;
  DirectHandle<Object> receiver;
  base::Vector<const DirectHandle<Object>> args;
  DirectHandle<Object> new_target;

  MicrotaskQueue* microtask_queue;

  Execution::MessageHandling message_handling;
  MaybeDirectHandle<Object>* exception_out;

  bool is_construct;
  Execution::Target execution_target;
  Builtin builtin = Builtin::kNoBuiltinId;
  SideEffectType overrider_side_effect_type = SideEffectType::kHasSideEffect;
};

// static
InvokeParams InvokeParams::SetUpForNew(
    Isolate* isolate, DirectHandle<Object> constructor,
    DirectHandle<Object> new_target,
    base::Vector<const DirectHandle<Object>> args,
    SideEffectType overrider_side_effect_type) {
  InvokeParams params;
  params.target = constructor;
  params.receiver = isolate->factory()->undefined_value();
  DCHECK(!params.IsScript());
  params.args = args;
  params.new_target = new_target;
  params.microtask_queue = nullptr;
  params.message_handling = Execution::MessageHandling::kReport;
  params.exception_out = nullptr;
  params.is_construct = true;
  params.execution_target = Execution::Target::kCallable;
  params.overrider_side_effect_type = overrider_side_effect_type;
  return params;
}

// static
InvokeParams InvokeParams::SetUpForCall(
    Isolate* isolate, DirectHandle<Object> callable,
    DirectHandle<Object> receiver,
    base::Vector<const DirectHandle<Object>> args) {
  InvokeParams params;
  params.target = callable;
  params.receiver = NormalizeReceiver(isolate, receiver);
  // Check for host-defined options argument for scripts.
  DCHECK_IMPLIES(params.IsScript(), args.size() == 1);
  DCHECK_IMPLIES(params.IsScript(), IsFixedArray(*args[0]));
  params.args = args;
  params.new_target = isolate->factory()->undefined_value();
  params.microtask_queue = nullptr;
  params.message_handling = Execution::MessageHandling::kReport;
  params.exception_out = nullptr;
  params.is_construct = false;
  params.execution_target = Execution::Target::kCallable;
  return params;
}

// static
InvokeParams InvokeParams::SetUpForTryCall(
    Isolate* isolate, DirectHandle<Object> callable,
    DirectHandle<Object> receiver,
    base::Vector<const DirectHandle<Object>> args,
    Execution::MessageHandling message_handling,
    MaybeDirectHandle<Object>* exception_out) {
  InvokeParams params;
  params.target = callable;
  params.receiver = NormalizeReceiver(isolate, receiver);
  // Check for host-defined options argument for scripts.
  DCHECK_IMPLIES(params.IsScript(), args.size() == 1);
  DCHECK_IMPLIES(params.IsScript(), IsFixedArray(*args[0]));
  params.args = args;
  params.new_target = isolate->factory()->undefined_value();
  params.microtask_queue = nullptr;
  params.message_handling = message_handling;
  params.exception_out = exception_out;
  params.is_construct = false;
  params.execution_target = Execution::Target::kCallable;
  return params;
}

// static
InvokeParams InvokeParams::SetUpForRunMicrotasks(
    Isolate* isolate, MicrotaskQueue* microtask_queue) {
  auto undefined = isolate->factory()->undefined_value();
  InvokeParams params;
  params.target = undefined;
  params.receiver = undefined;
  params.args = {};
  params.new_target = undefined;
  params.microtask_queue = microtask_queue;
  params.message_handling = Execution::MessageHandling::kReport;
  params.exception_out = nullptr;
  params.is_construct = false;
  params.execution_target = Execution::Target::kRunMicrotasks;
  return params;
}

// static
InvokeParams InvokeParams::SetUpForBuiltin(
    Isolate* isolate, Builtin builtin,
    base::Vector<const DirectHandle<Object>> args) {
  auto undefined = isolate->factory()->undefined_value();
  InvokeParams params;
  params.target = undefined;
  params.receiver = undefined;
  params.args = args;
  params.new_target = undefined;
  params.microtask_queue = nullptr;
  params.message_handling = Execution::MessageHandling::kReport;
  params.exception_out = nullptr;
  params.is_construct = false;
  params.execution_target = Execution::Target::kBuiltin;
  params.builtin = builtin;
  return params;
}

DirectHandle<Code> JSEntry(Isolate* isolate, Execution::Target execution_target,
                           bool is_construct) {
  if (is_construct) {
    DCHECK_EQ(Execution::Target::kCallable, execution_target);
    return BUILTIN_CODE(isolate, JSConstructEntry);
  } else if (execution_target == Execution::Target::kCallable) {
    DCHECK(!is_construct);
    return BUILTIN_CODE(isolate, JSEntry);
  } else if (execution_target == Execution::Target::kRunMicrotasks) {
    DCHECK(!is_construct);
    return BUILTIN_CODE(isolate, JSRunMicrotasksEntry);
  } else if (execution_target == Execution::Target::kBuiltin) {
    DCHECK(!is_construct);
    return BUILTIN_CODE(isolate, JSBuiltinEntry);
  }
  UNREACHABLE();
}

MaybeDirectHandle<Context> NewScriptContext(
    Isolate* isolate, DirectHandle<JSFunction> function,
    DirectHandle<FixedArray> host_defined_options) {
  // TODO(cbruni, 1244145): Use passed in host_defined_options.
  // Creating a script context is a side effect, so abort if that's not
  // allowed.
  if (isolate->should_check_side_effects()) {
    isolate->Throw(*isolate->factory()->NewEvalError(
        MessageTemplate::kNoSideEffectDebugEvaluate));
    return MaybeDirectHandle<Context>();
  }
  SaveAndSwitchContext save(isolate, function->context());
  Tagged<SharedFunctionInfo> sfi = function->shared();
  Handle<Script> script(Cast<Script>(sfi->script()), isolate);
  DirectHandle<ScopeInfo> scope_info(sfi->scope_info(), isolate);
  // Make sure this is the first time we're running this function.
  CHECK(IsNativeContext(function->context()));
  DirectHandle<NativeContext> native_context(
      Cast<NativeContext>(function->context()), isolate);
  DirectHandle<JSGlobalObject> global_object(native_context->global_object(),
                                             isolate);
  Handle<ScriptContextTable> script_context(
      native_context->script_context_table(), isolate);

  // Returns true, with a pending exception, if declaring `name` with `mode`
  // would be a disallowed redeclaration of a variable already present in
  // `script_context`. Reads `script_context`, so callers must keep it pointing
  // at the current table.
  auto has_lexical_clash = [&](DirectHandle<String> name,
                               VariableMode mode) -> bool {
    VariableLookupResult lookup;
    if (!script_context->Lookup(name, &lookup)) return false;
    if (!IsLexicalVariableMode(mode) && !IsLexicalVariableMode(lookup.mode)) {
      return false;
    }
    DirectHandle<Context> context(script_context->get(lookup.context_index),
                                  isolate);
    // If we are trying to redeclare a REPL-mode let as a let, REPL-mode const
    // as a const, REPL-mode using as a using and REPL-mode await using as an
    // await using allow it.
    if ((mode == lookup.mode && IsLexicalVariableMode(mode)) &&
        scope_info->IsReplModeScope() &&
        context->scope_info()->IsReplModeScope()) {
      return false;
    }
    // https://tc39.es/ecma262/#sec-globaldeclarationinstantiation:
    // If envRec.HasLexicalDeclaration(name) is true, throw a SyntaxError
    // exception.
    MessageLocation location(script, 0, 1);
    isolate->ThrowAt(isolate->factory()->NewSyntaxError(
                         MessageTemplate::kVarRedeclaration, name),
                     &location);
    return true;
  };

  // Find name clashes.
  const uint32_t initial_length = script_context->length(kAcquireLoad).value();
  for (auto name_it : ScopeInfo::IterateLocalNames(scope_info)) {
    Handle<String> name(name_it->name(), isolate);
    VariableMode mode = scope_info->ContextLocalMode(name_it->index());
    if (has_lexical_clash(name, mode)) return MaybeDirectHandle<Context>();

    if (IsLexicalVariableMode(mode)) {
      Maybe<bool> has_restricted = JSGlobalObject::HasRestrictedGlobalProperty(
          isolate, global_object, name);
      if (has_restricted.IsNothing()) return MaybeDirectHandle<Context>();
      if (has_restricted.FromJust()) {
        // https://tc39.es/ecma262/#sec-globaldeclarationinstantiation 3.a:
        // If envRec.HasVarDeclaration(name) is true, throw a SyntaxError
        // exception.
        // https://tc39.es/ecma262/#sec-globaldeclarationinstantiation 3.d:
        // If hasRestrictedGlobal is true, throw a SyntaxError exception.
        MessageLocation location(script, 0, 1);
        isolate->ThrowAt(isolate->factory()->NewSyntaxError(
                             MessageTemplate::kVarRedeclaration, name),
                         &location);
        return MaybeDirectHandle<Context>();
      }

      JSGlobalObject::InvalidatePropertyCell(global_object, name);

      // HasRestrictedGlobalProperty can run user code via a global-object
      // property interceptor, which may re-entrantly add script contexts and
      // replace the table. Reload it so the clash checks above on later
      // iterations (and the extension below) observe those additions instead
      // of clobbering them. PatchValue reuses the handle rather than allocating
      // one per iteration.
      script_context.PatchValue(native_context->script_context_table());
    }
  }

  // The per-name check above runs before that name's interceptor, so a
  // re-entrant declaration clashing with the current or an already-checked
  // name goes unnoticed there and ScriptContextTable::Add below would silently
  // add a duplicate. If an interceptor grew the table, re-check every name
  // against the now-final table, which contains all re-entrant additions.
  if (script_context->length(kAcquireLoad).value() != initial_length) {
    for (auto name_it : ScopeInfo::IterateLocalNames(scope_info)) {
      Handle<String> name(name_it->name(), isolate);
      VariableMode mode = scope_info->ContextLocalMode(name_it->index());
      if (has_lexical_clash(name, mode)) return MaybeDirectHandle<Context>();
    }
  }

  DirectHandle<Context> result =
      isolate->factory()->NewScriptContext(native_context, scope_info);

  result->Initialize(isolate);
  // In REPL mode, we are allowed to add/modify let/const/using/await using
  // variables. We use the previous defined script context for those.
  const bool ignore_duplicates = scope_info->IsReplModeScope();
  DirectHandle<ScriptContextTable> new_script_context_table =
      ScriptContextTable::Add(isolate, script_context, result,
                              ignore_duplicates);
  native_context->synchronized_set_script_context_table(
      *new_script_context_table);
  return result;
}

V8_WARN_UNUSED_RESULT MaybeHandle<Object> Invoke(Isolate* isolate,
                                                 const InvokeParams& params) {
  RCS_SCOPE(isolate, RuntimeCallCounterId::kInvoke);
  DCHECK(!IsJSGlobalObject(*params.receiver));
  DCHECK_LE(params.args.size(), FixedArray::kMaxLength);
  DCHECK(!isolate->has_exception());
  // Runtime code must be able to get the "current" isolate from TLS, and this
  // must equal the isolate we execute in.
  DCHECK_EQ(isolate, Isolate::TryGetCurrent());

#if V8_ENABLE_WEBASSEMBLY
  // If we have PKU support for Wasm, ensure that code is currently write
  // protected for this thread.
  DCHECK_IMPLIES(wasm::GetWasmCodeManager()->HasMemoryProtectionKeySupport(),
                 !wasm::GetWasmCodeManager()->MemoryProtectionKeyWritable());
#endif  // V8_ENABLE_WEBASSEMBLY

#ifdef USE_SIMULATOR
  // Simulators use separate stacks for C++ and JS. JS stack overflow checks
  // are performed whenever a JS function is called. However, it can be the case
  // that the C++ stack grows faster than the JS stack, resulting in an overflow
  // there. Add a check here to make that less likely.
  StackLimitCheck check(isolate);
  if (check.HasOverflowed()) {
    isolate->StackOverflow();
    isolate->ReportPendingMessages(params.message_handling ==
                                   Execution::MessageHandling::kReport);
    return MaybeHandle<Object>();
  }
#endif

  // api callbacks can be called directly, unless we want to take the detour
  // through JS to set up a frame for break-at-entry.
  if (IsJSFunction(*params.target)) {
    auto function = Cast<JSFunction>(params.target);
    if ((!params.is_construct || IsConstructor(*function)) &&
        function->shared()->IsApiFunction() &&
        !function->shared()->BreakAtEntry(isolate)) {
      SaveAndSwitchContext save(isolate, function->context());
      DCHECK(IsJSGlobalObject(function->context()->global_object()));

      DirectHandle<Object> receiver = params.is_construct
                                          ? isolate->factory()->tdz_hole_value()
                                          : params.receiver;
      DirectHandle<FunctionTemplateInfo> fun_data(
          function->shared()->api_func_data(), isolate);
      auto value = Builtins::InvokeApiFunction(
          isolate, params.is_construct, fun_data, receiver, params.args,
          Cast<HeapObject>(params.new_target),
          params.overrider_side_effect_type);
      bool has_exception = value.is_null();
      DCHECK_EQ(has_exception, isolate->has_exception());
      if (has_exception) {
        isolate->ReportPendingMessages(params.message_handling ==
                                       Execution::MessageHandling::kReport);
        return MaybeHandle<Object>();
      } else {
        isolate->clear_pending_message();
      }
      return value;
    }
#ifdef DEBUG
    if (function->shared()->is_script()) {
      DCHECK(params.IsScript());
      DCHECK(IsJSGlobalProxy(*params.receiver));
      DCHECK_EQ(params.args.size(), 1);
      DCHECK(IsFixedArray(*params.args[0]));
    } else {
      DCHECK(!params.IsScript());
    }
#endif
    // Set up a ScriptContext when running scripts that need it.
    if (function->shared()->needs_script_context()) {
      DirectHandle<Context> context;
      DirectHandle<FixedArray> host_defined_options =
          const_cast<InvokeParams&>(params).GetAndResetHostDefinedOptions();
      if (!NewScriptContext(isolate, function, host_defined_options)
               .ToHandle(&context)) {
        isolate->ReportPendingMessages(params.message_handling ==
                                       Execution::MessageHandling::kReport);
        return MaybeHandle<Object>();
      }

      // We mutate the context if we allocate a script context. This is
      // guaranteed to only happen once in a native context since scripts will
      // always produce name clashes with themselves.
      function->set_context(*context);
    }
  }

  // Entering JavaScript.
  VMState<JS> state(isolate);
  if (!AllowJavascriptExecution::IsAllowed(isolate)) {
    GRACEFUL_FATAL("Invoke in DisallowJavascriptExecutionScope");
  }
  if (!ThrowOnJavascriptExecution::IsAllowed(isolate)) {
    isolate->ThrowIllegalOperation();
    isolate->ReportPendingMessages(params.message_handling ==
                                   Execution::MessageHandling::kReport);
    return MaybeHandle<Object>();
  }
  if (!DumpOnJavascriptExecution::IsAllowed(isolate)) {
    V8::GetCurrentPlatform()->DumpWithoutCrashing();
    if (params.is_construct) {
      // TODO(crbug.com/576333024): Fix callers to handle empty return values
      // without a pending exception when DumpOnJavascriptExecution disallows
      // execution.
      return isolate->factory()->NewJSObject(isolate->object_function());
    }
    return isolate->factory()->undefined_value();
  }
  isolate->IncrementJavascriptExecutionCounter();

  if (params.execution_target == Execution::Target::kCallable ||
      params.execution_target == Execution::Target::kBuiltin) {
    DirectHandle<NativeContext> context = isolate->native_context();
    if (!IsUndefined(context->script_execution_callback())) {
      v8::Context::AbortScriptExecutionCallback callback =
          v8::ToCData<v8::Context::AbortScriptExecutionCallback,
                      kApiAbortScriptExecutionCallbackTag>(
              isolate, context->script_execution_callback());
      v8::Isolate* api_isolate = reinterpret_cast<v8::Isolate*>(isolate);
      v8::Local<v8::Context> api_context = v8::Utils::ToLocal(context);
      callback(api_isolate, api_context);
      DCHECK(!isolate->has_exception());
      // TODO(http://crbug.com/486958027): temporary measure for figuring out
      // who tries to throw exceptions in C++ microtasks.
      {
        Tagged<Object> maybe_microtask =
            *isolate->factory()->current_microtask();
        if (IsCallbackTask(maybe_microtask)) {
          Tagged<Map> maybe_microtask_map;
          if (IsHeapObject(maybe_microtask)) {
            maybe_microtask_map = Cast<HeapObject>(maybe_microtask)->map();
          }
          void* target = params.execution_target == Execution::Target::kCallable
                             ? reinterpret_cast<void*>((*params.target).ptr())
                             : reinterpret_cast<void*>(
                                   static_cast<intptr_t>(params.builtin));
          isolate->PushStackTraceAndContinue(
              target, reinterpret_cast<void*>(maybe_microtask.ptr()),
              reinterpret_cast<void*>(maybe_microtask_map.ptr()),
              reinterpret_cast<void*>(callback));
        }
      }
      // Always throw an exception to abort execution, if callback exists.
      isolate->ThrowIllegalOperation();
      return MaybeHandle<Object>();
    }
  }

  // Placeholder for return value.
  Tagged<Object> value;
  DirectHandle<Code> code =
      JSEntry(isolate, params.execution_target, params.is_construct);
  {
    // Save and restore context around invocation.
    SaveContext save(isolate);

    if (v8_flags.clear_exceptions_on_js_entry) isolate->clear_exception();

    if (params.execution_target == Execution::Target::kCallable) {
      // clang-format off
      // {new_target}, {target}, {receiver}, return value: tagged pointers
      // {argv}: pointer to array of tagged pointers
      using JSEntryFunction = GeneratedCode<Address(
          Address root_register_value, Address new_target, Address target,
          Address receiver, intptr_t argc, Address** argv)>;
      // clang-format on
      JSEntryFunction stub_entry =
          JSEntryFunction::FromAddress(isolate, code->instruction_start());

      Address orig_func = (*params.new_target).ptr();
      Address func = (*params.target).ptr();
      Address recv = (*params.receiver).ptr();

      int argc = static_cast<int>(params.args.size());
#ifdef V8_ENABLE_DIRECT_HANDLE
      // TODO(42203211): Store the arguments to indirect handles because
      // generated code still expects them in indirect handles. A fresh handle
      // scope is introduced for these handles, which is then sealed. When this
      // is eventually removed, sealing can go back together with saving the
      // context for both branches.
      HandleScope scope_for_conversion(isolate);
      std::vector<IndirectHandle<Object>> args(argc);
      for (int i = 0; i < argc; ++i)
        args[i] = indirect_handle(params.args[i], isolate);
      Address** argv = reinterpret_cast<Address**>(args.data());
#else
      Address** argv = const_cast<Address**>(
          reinterpret_cast<Address* const*>(params.args.data()));
#endif

      // Block the allocation of handles without explicit handle scopes.
      SealHandleScope shs(isolate);

      RCS_SCOPE(isolate, RuntimeCallCounterId::kJS_Execution);
      value = Tagged<Object>(
          stub_entry.Call(isolate->isolate_data()->isolate_root(), orig_func,
                          func, recv, JSParameterCount(argc), argv));
    } else if (params.execution_target == Execution::Target::kRunMicrotasks) {
      // clang-format off
      // return value: tagged pointers
      // {microtask_queue}: pointer to a C++ object
      using JSEntryFunction = GeneratedCode<Address(
          Address root_register_value, MicrotaskQueue* microtask_queue)>;
      // clang-format on
      JSEntryFunction stub_entry =
          JSEntryFunction::FromAddress(isolate, code->instruction_start());

      // Block the allocation of handles without explicit handle scopes.
      SealHandleScope shs(isolate);

      RCS_SCOPE(isolate, RuntimeCallCounterId::kJS_Execution);
      value = Tagged<Object>(stub_entry.Call(
          isolate->isolate_data()->isolate_root(), params.microtask_queue));
    } else {
      DCHECK_EQ(Execution::Target::kBuiltin, params.execution_target);

      // Run builtins in the isolate's native context.
      isolate->set_context(*isolate->native_context());

#ifdef DEBUG
      DCHECK(!Builtins::HasJSLinkage(params.builtin));
      CallInterfaceDescriptor descriptor =
          Builtins::CallInterfaceDescriptorFor(params.builtin);
      DCHECK(descriptor.HasContextParameter());
      DCHECK_EQ(descriptor.GetParameterCount(),
                descriptor.GetRegisterParameterCount() +
                    descriptor.GetStackParameterCount());
      DCHECK_EQ(descriptor.GetParameterCount(),
                static_cast<int>(params.args.size()));
      DCHECK_LE(params.args.size(), Execution::kMaxCallBuiltinArgs);
#if defined(V8_TARGET_ARCH_IA32)
      DCHECK_LE(descriptor.GetRegisterParameterCount(),
                kMaxTFSBuiltinRegisterParams);
      DCHECK(descriptor.GetStackParameterCount() == 0 ||
             (descriptor.GetStackParameterCount() == 1 &&
              descriptor.GetRegisterParameterCount() ==
                  kMaxTFSBuiltinRegisterParams));
#else
      DCHECK_EQ(descriptor.GetStackParameterCount(), 0);
#endif
      // The descriptor must use the default parameter registers because
      // JSBuiltinEntryTrampoline is a generic builtin that does not know which
      // target builtin it is calling.
      DCHECK(descriptor.HasDefaultRegisterParameters());
      for (int i = 0; i < descriptor.GetParameterCount(); ++i) {
        DCHECK(descriptor.GetParameterType(i).IsTagged());
      }
      DCHECK_EQ(Builtins::SandboxingModeOf(params.builtin),
                CodeSandboxingMode::kSandboxed);
#endif  // DEBUG

      // clang-format off
      using JSBuiltinEntryFunction = GeneratedCode<Address(
          Address root_register_value, Address builtin_entry, Address arg0,
          Address arg1, Address arg2, Address arg3)>;
      // clang-format on
      JSBuiltinEntryFunction stub_entry = JSBuiltinEntryFunction::FromAddress(
          isolate, code->instruction_start());

      Address builtin_entry =
          isolate->builtin_entry_table()[Builtins::ToInt(params.builtin)];
      auto arg = [&](size_t i) -> Address {
        return i < params.args.size() ? (*params.args[i]).ptr()
                                      : Smi::zero().ptr();
      };

      // Block the allocation of handles without explicit handle scopes.
      SealHandleScope shs(isolate);

      RCS_SCOPE(isolate, RuntimeCallCounterId::kJS_Execution);
      value = Tagged<Object>(
          stub_entry.Call(isolate->isolate_data()->isolate_root(),
                          builtin_entry, arg(0), arg(1), arg(2), arg(3)));
    }
  }

#ifdef VERIFY_HEAP
  if (v8_flags.verify_heap) {
    Object::ObjectVerify(value, isolate);
  }
#endif

  // Update the pending exception flag and return the value.
  bool has_exception = IsExceptionHole(value);
  DCHECK_EQ(has_exception, isolate->has_exception());
  if (has_exception) {
    isolate->ReportPendingMessages(params.message_handling ==
                                   Execution::MessageHandling::kReport);
    return MaybeHandle<Object>();
  } else {
    isolate->clear_pending_message();
  }

  return Handle<Object>(value, isolate);
}

MaybeDirectHandle<Object> InvokeWithTryCatch(Isolate* isolate,
                                             const InvokeParams& params) {
  DCHECK_IMPLIES(v8_flags.strict_termination_checks,
                 !isolate->is_execution_terminating());
  MaybeDirectHandle<Object> maybe_result;
  if (params.exception_out != nullptr) {
    *params.exception_out = {};
  }

  // Enter a try-block while executing the JavaScript code. To avoid
  // duplicate error printing it must be non-verbose.  Also, to avoid
  // creating message objects during stack overflow we shouldn't
  // capture messages.
  v8::TryCatch catcher(reinterpret_cast<v8::Isolate*>(isolate));
  catcher.SetVerbose(false);
  catcher.SetCaptureMessage(false);
  Isolate::MarkTryCatchInternal(&catcher);

  maybe_result = Invoke(isolate, params);

  if (V8_LIKELY(!maybe_result.is_null())) {
    DCHECK(!isolate->has_exception());
    return maybe_result;
  }

  DCHECK(isolate->has_exception());
  if (isolate->is_execution_terminating()) {
    return maybe_result;
  }

  if (params.exception_out != nullptr) {
    DCHECK(catcher.HasCaught());
    *params.exception_out = v8::Utils::OpenDirectHandle(*catcher.Exception());
  }

  return maybe_result;
}

}  // namespace

// static
MaybeHandle<Object> Execution::Call(
    Isolate* isolate, DirectHandle<Object> callable,
    DirectHandle<Object> receiver,
    base::Vector<const DirectHandle<Object>> args) {
  // Use Execution::CallScript instead for scripts:
  DCHECK_IMPLIES(IsJSFunction(*callable),
                 !Cast<JSFunction>(*callable)->shared()->is_script());
  return Invoke(isolate,
                InvokeParams::SetUpForCall(isolate, callable, receiver, args));
}

// static
MaybeHandle<Object> Execution::CallScript(
    Isolate* isolate, DirectHandle<JSFunction> script_function,
    DirectHandle<Object> receiver, DirectHandle<Object> host_defined_options) {
  DCHECK(script_function->shared()->is_script());
  DCHECK(IsJSGlobalProxy(*receiver) || IsJSGlobalObject(*receiver));
  return Invoke(isolate,
                InvokeParams::SetUpForCall(isolate, script_function, receiver,
                                           {&host_defined_options, 1}));
}

MaybeHandle<Object> Execution::CallBuiltin(
    Isolate* isolate, DirectHandle<JSFunction> builtin,
    DirectHandle<Object> receiver,
    base::Vector<const DirectHandle<Object>> args) {
  DCHECK(builtin->code(isolate)->is_builtin());
  DisableBreak no_break(isolate->debug());
  return Invoke(isolate,
                InvokeParams::SetUpForCall(isolate, builtin, receiver, args));
}

MaybeHandle<Object> Execution::CallBuiltin(
    Isolate* isolate, Builtin builtin,
    base::Vector<const DirectHandle<Object>> args) {
  DisableBreak no_break(isolate->debug());
  return Invoke(isolate, InvokeParams::SetUpForBuiltin(isolate, builtin, args));
}

// static
MaybeDirectHandle<JSReceiver> Execution::New(
    Isolate* isolate, DirectHandle<Object> constructor,
    base::Vector<const DirectHandle<Object>> args) {
  return New(isolate, constructor, constructor, args);
}

// static
MaybeDirectHandle<JSReceiver> Execution::New(
    Isolate* isolate, DirectHandle<Object> constructor,
    DirectHandle<Object> new_target,
    base::Vector<const DirectHandle<Object>> args,
    SideEffectType overrider_side_effect_type) {
  return Cast<JSReceiver>(Invoke(
      isolate, InvokeParams::SetUpForNew(isolate, constructor, new_target, args,
                                         overrider_side_effect_type)));
}

// static
MaybeDirectHandle<Object> Execution::TryCallScript(
    Isolate* isolate, DirectHandle<JSFunction> script_function,
    DirectHandle<Object> receiver,
    DirectHandle<FixedArray> host_defined_options) {
  DCHECK(script_function->shared()->is_script());
  DCHECK(IsJSGlobalProxy(*receiver) || IsJSGlobalObject(*receiver));
  DirectHandle<Object> argument = host_defined_options;
  return InvokeWithTryCatch(
      isolate, InvokeParams::SetUpForTryCall(
                   isolate, script_function, receiver, {&argument, 1},
                   MessageHandling::kKeepPending, nullptr));
}

// static
MaybeDirectHandle<Object> Execution::TryCall(
    Isolate* isolate, DirectHandle<Object> callable,
    DirectHandle<Object> receiver,
    base::Vector<const DirectHandle<Object>> args,
    MessageHandling message_handling,
    MaybeDirectHandle<Object>* exception_out) {
  // Use Execution::TryCallScript instead for scripts:
  DCHECK_IMPLIES(IsJSFunction(*callable),
                 !Cast<JSFunction>(*callable)->shared()->is_script());
  return InvokeWithTryCatch(
      isolate, InvokeParams::SetUpForTryCall(isolate, callable, receiver, args,
                                             message_handling, exception_out));
}

// static
MaybeDirectHandle<Object> Execution::TryRunMicrotasks(
    Isolate* isolate, MicrotaskQueue* microtask_queue) {
  return InvokeWithTryCatch(
      isolate, InvokeParams::SetUpForRunMicrotasks(isolate, microtask_queue));
}

struct StackHandlerMarker {
  Address next;
  Address padding;
};
static_assert(offsetof(StackHandlerMarker, next) ==
              StackHandlerConstants::kNextOffset);
static_assert(offsetof(StackHandlerMarker, padding) ==
              StackHandlerConstants::kPaddingOffset);
static_assert(sizeof(StackHandlerMarker) == StackHandlerConstants::kSize);

#if V8_ENABLE_WEBASSEMBLY
void Execution::CallWasm(Isolate* isolate, DirectHandle<Code> wrapper_code,
                         WasmCodePointer wasm_call_target,
                         DirectHandle<Object> object_ref, Address packed_args) {
  // Runtime code must be able to get the "current" isolate from TLS, and this
  // must equal the isolate we execute in.
  DCHECK_EQ(isolate, Isolate::TryGetCurrent());

  using WasmEntryStub = GeneratedCode<Address(
      uint32_t target, Address object_ref, Address argv, Address c_entry_fp)>;
  WasmEntryStub stub_entry =
      WasmEntryStub::FromAddress(isolate, wrapper_code->instruction_start());

  // Save and restore context around invocation and block the
  // allocation of handles without explicit handle scopes.
  SaveContext save(isolate);
  SealHandleScope shs(isolate);

  Address saved_c_entry_fp = *isolate->c_entry_fp_address();
  Address saved_js_entry_sp = *isolate->js_entry_sp_address();
  if (saved_js_entry_sp == kNullAddress) {
    *isolate->js_entry_sp_address() = GetCurrentStackPosition();
  }
  StackHandlerMarker stack_handler;
  stack_handler.next = isolate->thread_local_top()->handler_;
#ifdef V8_USE_ADDRESS_SANITIZER
  stack_handler.padding = GetCurrentStackPosition();
#else
  stack_handler.padding = 0;
#endif
  isolate->thread_local_top()->handler_ =
      reinterpret_cast<Address>(&stack_handler);

  {
    RCS_SCOPE(isolate, RuntimeCallCounterId::kJS_Execution);
    static_assert(wasm::CWasmEntryParameters::kCodeEntry == 0);
    static_assert(wasm::CWasmEntryParameters::kObjectRef == 1);
    static_assert(wasm::CWasmEntryParameters::kArgumentsBuffer == 2);
    static_assert(wasm::CWasmEntryParameters::kCEntryFp == 3);
    Address result =
        stub_entry.CallSandboxed(wasm_call_target.value(), (*object_ref).ptr(),
                                 packed_args, saved_c_entry_fp);
    if (result != kNullAddress) isolate->set_exception(Tagged<Object>(result));
  }

  isolate->thread_local_top()->handler_ = stack_handler.next;
  if (saved_js_entry_sp == kNullAddress) {
    *isolate->js_entry_sp_address() = saved_js_entry_sp;
  }
  *isolate->c_entry_fp_address() = saved_c_entry_fp;
}
#endif  // V8_ENABLE_WEBASSEMBLY

}  // namespace internal
}  // namespace v8

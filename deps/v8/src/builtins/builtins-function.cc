// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/builtins/builtins-utils-inl.h"
#include "src/builtins/builtins.h"
#include "src/codegen/code-factory.h"
#include "src/codegen/compiler.h"
#include "src/handles/handle-scope-implementer-inl.h"
#include "src/logging/counters.h"
#include "src/numbers/conversions.h"
#include "src/objects/api-callbacks.h"
#include "src/objects/lookup.h"
#include "src/objects/objects-inl.h"
#include "src/strings/string-builder-inl.h"

namespace v8 {
namespace internal {

namespace {

// Legacy path for ModifyCodeGenerationFromStringsCallback2: returns an
// embedder-provided source string, if any, or converts {arg} to a string.
// Throws if the embedder disallows code generation or ToString fails.
MaybeDirectHandle<String> GetDynamicFunctionArgumentStringLegacy(
    Isolate* isolate, DirectHandle<JSFunction> target, DirectHandle<Object> arg,
    bool is_code_like) {
  if (IsJSReceiver(*arg) && isolate->modify_code_gen_callback()) {
    Handle<Object> source = indirect_handle(arg, isolate);
    bool codegen_allowed;
    if (!Compiler::ModifyCodeGenerationFromStrings(
             isolate, direct_handle(target->native_context(), isolate), &source,
             is_code_like)
             .To(&codegen_allowed)) {
      return {};
    }
    if (!codegen_allowed) {
      Handle<Object> error_message =
          target->native_context()->ErrorMessageForCodeGenerationFromStrings();
      THROW_NEW_ERROR(
          isolate,
          NewEvalError(MessageTemplate::kCodeGenFromStrings, error_message));
    }
    // The callback returned a modified source string.
    if (IsString(*source)) return Cast<String>(source);
  }

  return Object::ToString(isolate, arg);
}

// Converts a single parameter or body argument of CreateDynamicFunction
// (ECMA-262 section 20.2.1.1.1) to a String. Despite its name,
// HostGetCodeForEval (section 19.2.1.3) is used here as well as in eval():
// when an argument is an Object (such as Blink's TrustedScript), the host can
// return its internal source string directly without invoking user-overridable
// ToString(). If the host returns ~no-code~ (undefined) or the argument is
// not an Object, fall back to Object::ToString().
MaybeDirectHandle<String> ConvertDynamicFunctionArgument(
    Isolate* isolate, DirectHandle<NativeContext> callee_context,
    DirectHandle<Object> arg) {
  if (DirectHandle<JSReceiver> receiver; TryCast(arg, &receiver)) {
    DirectHandle<UnionOf<String, Undefined>> code_or_undefined;
    ASSIGN_RETURN_ON_EXCEPTION(
        isolate, code_or_undefined,
        Compiler::GetCodeForEval(isolate, callee_context, receiver));
    if (DirectHandle<String> code; TryCast(code_or_undefined, &code)) {
      return code;
    }
  }
  return Object::ToString(isolate, arg);
}

// ES6 section 19.2.1.1.1 CreateDynamicFunction
MaybeDirectHandle<Object> CreateDynamicFunction(Isolate* isolate,
                                                BuiltinArguments args,
                                                const char* token) {
  // Compute number of arguments, ignoring the receiver.
  DCHECK_LE(1, args.length());
  int const argc = args.length() - 1;

  DirectHandle<JSFunction> target = args.target();
  DirectHandle<JSObject> target_global_proxy(target->global_proxy(), isolate);

  if (!Builtins::AllowDynamicFunction(isolate, target, target_global_proxy)) {
    isolate->CountUsage(v8::Isolate::kFunctionConstructorReturnedUndefined);
    // TODO(verwaest): We would like to throw using the calling context instead
    // of the entered context but we don't currently have access to that.
    HandleScopeImplementer* impl = isolate->handle_scope_implementer();
    SaveAndSwitchContext save(isolate,
                              impl->LastEnteredContext()->native_context());
    THROW_NEW_ERROR(isolate, NewTypeError(MessageTemplate::kNoAccess));
  }

  DirectHandle<NativeContext> callee_context(target->native_context(), isolate);

  // Use an embedder-provided source string when available; otherwise, fall
  // back to ToString().
  DirectHandleSmallVector<Object, 8> parameter_args(isolate);
  DirectHandleSmallVector<String, 8> parameter_strings(isolate);
  if (argc > 1) {
    parameter_args.reserve(argc - 1);
    parameter_strings.reserve(argc - 1);
  }

  // Legacy path: whether the overall constructed function should be treated as
  // code-like, for use by Compiler::GetFunctionFromString below. A call with no
  // arguments has nothing trustworthy to base "code-like" on, so it starts
  // false instead of true.
  bool is_code_like = argc > 0;
  DirectHandle<Object> body_arg = isolate->factory()->empty_string();
  DirectHandle<String> body_string = isolate->factory()->empty_string();
  for (int i = 1; i <= argc; ++i) {
    DirectHandle<Object> arg = args.at(i);
    DirectHandle<String> argument_string;
    // Re-check on every iteration because ToString() or the callback itself may
    // install or clear modify_code_gen_callback() reentrantly.
    if (isolate->modify_code_gen_callback()) {
      bool argument_is_code_like = Object::IsCodeLike(*arg, isolate);
      is_code_like &= argument_is_code_like;
      ASSIGN_RETURN_ON_EXCEPTION(
          isolate, argument_string,
          GetDynamicFunctionArgumentStringLegacy(isolate, target, arg,
                                                 argument_is_code_like));
    } else {
      // Handles both SetHostCompileStringsCallbacks (where both callbacks are
      // non-null) and the default no-callback case (where neither is set, so
      // ConvertDynamicFunctionArgument falls back to Object::ToString and
      // EnsureCanCompileStrings enforces allow_code_gen_from_strings).
      DCHECK_EQ(isolate->host_ensure_can_compile_strings_callback() != nullptr,
                isolate->host_get_code_for_eval_callback() != nullptr);
      // Conservatively clear is_code_like in case modify_code_gen_callback is
      // installed later during argument ToString().
      is_code_like = false;
      ASSIGN_RETURN_ON_EXCEPTION(
          isolate, argument_string,
          ConvertDynamicFunctionArgument(isolate, callee_context, arg));
    }
    if (i < argc) {
      parameter_args.push_back(arg);
      parameter_strings.push_back(argument_string);
    } else {
      body_arg = arg;
      body_string = argument_string;
    }
  }

  // Build the source string.
  DirectHandle<String> source;
  int parameters_end_pos = kNoSourcePosition;
  {
    IncrementalStringBuilder builder(isolate);
    builder.AppendCharacter('(');
    builder.AppendCString(token);
    builder.AppendCStringLiteral(" anonymous(");
    for (size_t i = 0; i < parameter_strings.size(); ++i) {
      if (i > 0) builder.AppendCharacter(',');
      builder.AppendString(parameter_strings[i]);
    }
    builder.AppendCharacter('\n');
    parameters_end_pos = builder.Length();
    builder.AppendCStringLiteral(") {\n");
    builder.AppendString(body_string);
    builder.AppendCStringLiteral("\n})");
    ASSIGN_RETURN_ON_EXCEPTION(isolate, source, builder.Finish());
  }

  // Compile the string in the constructor and not a helper so that errors to
  // come from here.
  DirectHandle<JSFunction> function;
  {
    if (isolate->modify_code_gen_callback()) {
      ASSIGN_RETURN_ON_EXCEPTION(
          isolate, function,
          Compiler::GetFunctionFromString(isolate, callee_context,
                                          indirect_handle(source, isolate),
                                          parameters_end_pos, is_code_like));
    } else {
      if (IsFalse(callee_context->allow_code_gen_from_strings())) {
        // ECMA-262 HostEnsureCanCompileStrings receives the unparenthesized
        // function string ("function anonymous(...) {\n...\n}").
        uint32_t source_length = source->length();
        CHECK_GE(source_length, 2u);
        DirectHandle<String> code_string =
            isolate->factory()->NewSubString(source, 1, source_length - 1);
        if (!Compiler::EnsureCanCompileStrings(
                isolate, callee_context,
                {parameter_strings.data(), parameter_strings.size()},
                body_string, code_string, v8::CodeCompilationType::kFunction,
                {parameter_args.data(), parameter_args.size()}, body_arg)) {
          return {};
        }
      }
      ASSIGN_RETURN_ON_EXCEPTION(
          isolate, function,
          Compiler::GetFunctionFromValidatedString(
              isolate, callee_context, source, ONLY_SINGLE_FUNCTION_LITERAL,
              parameters_end_pos));
    }
    DirectHandle<Object> result;
    ASSIGN_RETURN_ON_EXCEPTION(
        isolate, result,
        Execution::Call(isolate, function, target_global_proxy, {}));
    function = Cast<JSFunction>(result);
    function->shared()->set_name_should_print_as_anonymous(true);
  }

  // If new.target is equal to target then the function created
  // is already correctly setup and nothing else should be done
  // here. But if new.target is not equal to target then we are
  // have a Function builtin subclassing case and therefore the
  // function has wrong initial map. To fix that we create a new
  // function object with correct initial map.
  DirectHandle<Object> unchecked_new_target = args.new_target();
  if (!IsUndefined(*unchecked_new_target) &&
      !unchecked_new_target.is_identical_to(target)) {
    DirectHandle<JSReceiver> new_target =
        Cast<JSReceiver>(unchecked_new_target);
    DirectHandle<Map> initial_map;
    ASSIGN_RETURN_ON_EXCEPTION(
        isolate, initial_map,
        JSFunction::GetDerivedMap(isolate, target, new_target));

    DirectHandle<SharedFunctionInfo> shared_info(function->shared(), isolate);
    DirectHandle<Context> context(function->context(), isolate);
    function = Factory::JSFunctionBuilder{isolate, shared_info, context}
                   .set_map(initial_map)
                   .set_allocation_type(AllocationType::kYoung)
                   .Build();
  }
  return function;
}

}  // namespace

// ES6 section 19.2.1.1 Function ( p1, p2, ... , pn, body )
BUILTIN(FunctionConstructor) {
  HandleScope scope(isolate);
  DirectHandle<Object> result;
  ASSIGN_RETURN_FAILURE_ON_EXCEPTION(
      isolate, result, CreateDynamicFunction(isolate, args, "function"));
  return *result;
}

// ES6 section 25.2.1.1 GeneratorFunction (p1, p2, ... , pn, body)
BUILTIN(GeneratorFunctionConstructor) {
  HandleScope scope(isolate);
  RETURN_RESULT_OR_FAILURE(isolate,
                           CreateDynamicFunction(isolate, args, "function*"));
}

BUILTIN(AsyncFunctionConstructor) {
  HandleScope scope(isolate);
  DirectHandle<Object> maybe_func;
  ASSIGN_RETURN_FAILURE_ON_EXCEPTION(
      isolate, maybe_func,
      CreateDynamicFunction(isolate, args, "async function"));
  if (!IsJSFunction(*maybe_func)) return *maybe_func;

  // Do not lazily compute eval position for AsyncFunction, as they may not be
  // determined after the function is resumed.
  auto func = Cast<JSFunction>(maybe_func);
  DirectHandle<Script> script(Cast<Script>(func->shared()->script()), isolate);
  int position = Script::GetEvalPosition(isolate, script);
  USE(position);

  return *func;
}

// https://tc39.es/proposal-async-iteration/#sec-asyncgeneratorfunction-constructor
BUILTIN(AsyncGeneratorFunctionConstructor) {
  HandleScope scope(isolate);
  DirectHandle<Object> maybe_func;
  ASSIGN_RETURN_FAILURE_ON_EXCEPTION(
      isolate, maybe_func,
      CreateDynamicFunction(isolate, args, "async function*"));
  if (!IsJSFunction(*maybe_func)) return *maybe_func;

  // Do not lazily compute eval position for AsyncFunction, as they may not be
  // determined after the function is resumed.
  auto func = Cast<JSFunction>(maybe_func);
  DirectHandle<Script> script(Cast<Script>(func->shared()->script()), isolate);
  int position = Script::GetEvalPosition(isolate, script);
  USE(position);

  return *func;
}

namespace {

enum class ProtoSource {
  kNormalFunction,
  kUseTargetPrototype,
};

Tagged<Object> DoFunctionBind(Isolate* isolate, BuiltinArguments args,
                              ProtoSource proto_source) {
  HandleScope scope(isolate);
  DCHECK_LE(1, args.length());
  if (!IsCallable(*args.receiver())) {
    THROW_NEW_ERROR_RETURN_FAILURE(
        isolate, NewTypeError(MessageTemplate::kFunctionBind));
  }

  // Allocate the bound function with the given {this_arg} and {args}.
  DirectHandle<JSReceiver> target = args.at<JSReceiver>(0);
  DirectHandle<JSAny> this_arg = isolate->factory()->undefined_value();
  DirectHandleSmallVector<Object, 8> argv(isolate,
                                          std::max(0, args.length() - 2));
  if (args.length() > 1) {
    this_arg = args.at<JSAny>(1);
    for (int i = 2; i < args.length(); ++i) {
      argv[i - 2] = args.at(i);
    }
  }

  DirectHandle<JSPrototype> proto;
  if (proto_source == ProtoSource::kUseTargetPrototype) {
    // Determine the prototype of the {target_function}.
    ASSIGN_RETURN_FAILURE_ON_EXCEPTION(
        isolate, proto, JSReceiver::GetPrototype(isolate, target));
  } else if (proto_source == ProtoSource::kNormalFunction) {
    DirectHandle<NativeContext> native_context(
        isolate->global_object()->native_context(), isolate);
    auto function_proto = native_context->function_prototype();
    proto = direct_handle(function_proto, isolate);
  } else {
    UNREACHABLE();
  }

  DirectHandle<JSBoundFunction> function;
  ASSIGN_RETURN_FAILURE_ON_EXCEPTION(
      isolate, function,
      isolate->factory()->NewJSBoundFunction(
          target, this_arg, {argv.data(), argv.size()}, proto));
  Maybe<bool> result =
      JSFunctionOrBoundFunctionOrWrappedFunction::CopyNameAndLength(
          isolate, function, target, isolate->factory()->bound__string(),
          static_cast<int>(argv.size()));
  if (result.IsNothing()) {
    DCHECK(isolate->has_exception());
    return ReadOnlyRoots(isolate).exception();
  }
  return *function;
}

}  // namespace

// ES6 section 19.2.3.2 Function.prototype.bind ( thisArg, ...args )
BUILTIN(FunctionPrototypeBind) {
  return DoFunctionBind(isolate, args, ProtoSource::kUseTargetPrototype);
}

// https://tc39.es/ecma262/#sec-function.prototype.tostring
BUILTIN(FunctionPrototypeToString) {
  HandleScope scope(isolate);
  DirectHandle<Object> receiver = args.receiver();
  if (IsJSBoundFunction(*receiver)) {
    return *JSBoundFunction::ToString(isolate, Cast<JSBoundFunction>(receiver));
  }
  if (IsJSFunction(*receiver)) {
    RETURN_RESULT_OR_FAILURE(
        isolate, JSFunction::ToString(isolate, Cast<JSFunction>(receiver)));
  }
  // With the revised toString behavior, all callable objects are valid
  // receivers for this method.
  if (IsJSReceiver(*receiver) &&
      Cast<JSReceiver>(*receiver)->map()->is_callable()) {
    return ReadOnlyRoots(isolate).function_native_code_string();
  }
  THROW_NEW_ERROR_RETURN_FAILURE(
      isolate, NewTypeError(MessageTemplate::kNotGeneric,
                            isolate->factory()->NewStringFromAsciiChecked(
                                "Function.prototype.toString"),
                            isolate->factory()->Function_string()));
}

namespace {

bool IsSloppyNormalJSFunction(Tagged<Object> receiver) {
  if (!IsJSFunction(receiver)) return false;
  Tagged<JSFunction> function = Cast<JSFunction>(receiver);
  return function->shared()->IsSloppyNormalJSFunction();
}

}  // namespace

BUILTIN(FunctionPrototypeLegacyArgumentsGetter) {
  HandleScope scope(isolate);
  DirectHandle<Object> receiver = args.receiver();
  if (!IsSloppyNormalJSFunction(*receiver)) {
    THROW_NEW_ERROR_RETURN_FAILURE(
        isolate, NewTypeError(MessageTemplate::kStrictPoisonPill));
  }
  // Only count if we hit the non-throwing, compat behavior.
  isolate->CountUsage(v8::Isolate::kFunctionPrototypeArguments);
  return *Accessors::GetLegacyFunctionArguments(isolate,
                                                Cast<JSFunction>(receiver));
}

BUILTIN(FunctionPrototypeLegacyArgumentsSetter) {
  HandleScope scope(isolate);
  if (!IsSloppyNormalJSFunction(*args.receiver())) {
    THROW_NEW_ERROR_RETURN_FAILURE(
        isolate, NewTypeError(MessageTemplate::kStrictPoisonPill));
  }
  // Only count if we hit the non-throwing, compat behavior.
  isolate->CountUsage(v8::Isolate::kFunctionPrototypeArguments);
  return ReadOnlyRoots(isolate).undefined_value();
}

BUILTIN(FunctionPrototypeLegacyCallerGetter) {
  HandleScope scope(isolate);
  DirectHandle<Object> receiver = args.receiver();
  if (!IsSloppyNormalJSFunction(*receiver)) {
    THROW_NEW_ERROR_RETURN_FAILURE(
        isolate, NewTypeError(MessageTemplate::kStrictPoisonPill));
  }
  // Only count if we hit the non-throwing, compat behavior.
  isolate->CountUsage(v8::Isolate::kFunctionPrototypeCaller);
  return *Accessors::GetLegacyFunctionCaller(isolate,
                                             Cast<JSFunction>(receiver));
}

BUILTIN(FunctionPrototypeLegacyCallerSetter) {
  HandleScope scope(isolate);
  if (!IsSloppyNormalJSFunction(*args.receiver())) {
    THROW_NEW_ERROR_RETURN_FAILURE(
        isolate, NewTypeError(MessageTemplate::kStrictPoisonPill));
  }
  // Only count if we hit the non-throwing, compat behavior.
  isolate->CountUsage(v8::Isolate::kFunctionPrototypeCaller);
  return ReadOnlyRoots(isolate).undefined_value();
}

}  // namespace internal
}  // namespace v8

// Copyright 2015 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/debug/debug-scopes.h"

#include <optional>

#include "src/ast/modules.h"
#include "src/debug/debug-scope-info.h"
#include "src/debug/debug.h"
#include "src/execution/frames-inl.h"
#include "src/objects/contexts-inl.h"
#include "src/objects/js-generator-inl.h"
#include "src/objects/source-text-module.h"
#include "src/objects/string-set.h"
#include "src/sandbox/check.h"
#include "src/utils/ostreams.h"

namespace v8 {
namespace internal {

namespace {

bool ContextMatchesScopeType(const DebugScriptScope& scope,
                             Tagged<Context> context) {
  if (context->IsDebugEvaluateContext()) return false;
  Tagged<ScopeInfo> scope_info = context->scope_info();
  if (scope_info->IsEmpty()) return false;
  if ((scope.scope_type() == SCRIPT_SCOPE ||
       scope.scope_type() == REPL_MODE_SCOPE) &&
      IsNativeContext(context)) {
    return true;
  }
  return scope_info->scope_type() == scope.scope_type();
}

}  // namespace

ScopeIterator::ScopeIterator(Isolate* isolate, FrameInspector* frame_inspector)
    : isolate_(isolate),
      frame_inspector_(frame_inspector),
      function_(frame_inspector_->GetFunction()),
      script_(frame_inspector_->GetScript()) {
#if V8_ENABLE_WEBASSEMBLY
  if (frame_inspector->IsWasm()) {
    return;
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  if (!IsContext(*frame_inspector->GetContext())) {
    // Optimized frame, context or function cannot be materialized. Give up.
    return;
  }
  context_ = Cast<Context>(frame_inspector->GetContext());

#if V8_ENABLE_WEBASSEMBLY
  // We should not instantiate a ScopeIterator for wasm frames.
  DCHECK_NE(Script::Type::kWasm, frame_inspector->GetScript()->type());
#endif  // V8_ENABLE_WEBASSEMBLY

  TryParseAndRetrieveScopes();
}

ScopeIterator::~ScopeIterator() = default;

DirectHandle<Object> ScopeIterator::GetFunctionDebugName() const {
  if (!function_.is_null()) {
    return JSFunction::GetDebugName(isolate_, function_);
  }

  if (HasScope()) {
    // If the enclosing function has no context, `context_->closure_context()`
    // belongs to some further outer function and can't be used for the name.
    std::optional<DebugScriptScope> scope = current_scope();
    while (scope.has_value() && !scope->is_function_scope()) {
      scope = scope->parent();
    }
    if (!scope.has_value() || !scope->needs_context()) {
      return isolate_->factory()->undefined_value();
    }
  }

  if (!IsNativeContext(*context_)) {
    DisallowGarbageCollection no_gc;
    Tagged<ScopeInfo> closure_info = context_->closure_context()->scope_info();
    DirectHandle<String> debug_name(closure_info->FunctionDebugName(),
                                    isolate_);
    if (debug_name->length() > 0) return debug_name;
  }
  return isolate_->factory()->undefined_value();
}

ScopeIterator::ScopeIterator(Isolate* isolate,
                             DirectHandle<JSFunction> function)
    : isolate_(isolate), context_(function->context(), isolate) {
  if (!function->shared()->IsSubjectToDebugging()) {
    context_ = Handle<Context>();
    return;
  }
  script_ = handle(Cast<Script>(function->shared()->script()), isolate);
  UnwrapEvaluationContext();
}

ScopeIterator::ScopeIterator(Isolate* isolate,
                             Handle<JSGeneratorObject> generator)
    : isolate_(isolate),
      generator_(generator),
      function_(generator->function(), isolate),
      context_(generator->context(), isolate),
      script_(Cast<Script>(function_->shared()->script()), isolate) {
  CHECK(function_->shared()->IsSubjectToDebugging());
  TryParseAndRetrieveScopes();
}

void ScopeIterator::Restart() {
  DCHECK_NOT_NULL(frame_inspector_);
  function_ = frame_inspector_->GetFunction();
  context_ = Cast<Context>(frame_inspector_->GetContext());
  // Iteration may have moved on to the caller's script of a direct eval.
  script_ = frame_inspector_->GetScript();
  debug_scope_info_ = EnsureDebugScriptScopeInfo(isolate_, script_);
  current_scope_index_ = start_scope_index_;
  DCHECK_NE(current_scope_index_, -1);
  unwrapped_debug_evaluate_context_ = false;
  UnwrapEvaluationContext();
  UnwindToCurrentScopeContext();
  seen_script_scope_ = false;
}

void ScopeIterator::TryParseAndRetrieveScopes() {
  // Catch the case when the debugger stops in an internal function.
  DirectHandle<SharedFunctionInfo> shared_info(function_->shared(), isolate_);
  if (IsUndefined(shared_info->script())) {
    current_scope_index_ = closure_scope_index_ = start_scope_index_ = -1;
    context_ = handle(function_->context(), isolate_);
    function_ = Handle<JSFunction>();
    return;
  }

  // The source position at return may not be consistent with the active nested
  // contexts because `Return` does not pop block, catch, or with contexts.
  // Detect return-position pauses from the frame's original bytecode even when
  // breakpoints have already been removed while paused.
  const bool ignore_nested_scopes =
      frame_inspector_ != nullptr &&
      isolate_->debug()->IsBreakAtReturn(GetFrame());

  DirectHandle<Script> script(Cast<Script>(shared_info->script()), isolate_);
  debug_scope_info_ = EnsureDebugScriptScopeInfo(isolate_, script);
  if (debug_scope_info_.is_null()) {
    // A failed reparse indicates that the preparser has diverged from the
    // parser, that the preparse data given to the initial parse was faulty, or
    // a stack overflow.
    // Silently fail by presenting an empty context chain.
    context_ = Handle<Context>();
    return;
  }

  std::optional<DebugScriptScope> debug_closure_scope =
      FindClosureScope(debug_scope_info_, *shared_info);
  if (!debug_closure_scope.has_value()) {
    context_ = Handle<Context>();
    return;
  }
  closure_scope_index_ = debug_closure_scope->scope_index();
  start_scope_index_ =
      ignore_nested_scopes
          ? closure_scope_index_
          : FindInnermostScope(*debug_closure_scope, GetSourcePosition())
                .scope_index();
  current_scope_index_ = start_scope_index_;

  UnwrapEvaluationContext();
  UnwindToCurrentScopeContext();
}

void ScopeIterator::UnwindToCurrentScopeContext() {
  if (!InPausedFunctionScopes()) return;

  DisallowGarbageCollection no_gc;
  Tagged<Context> outer_context = UnwrapEvaluationContext(function_->context());

  auto is_outer_context = [&](Tagged<Context> context) {
    if (context == outer_context) return true;
    // Cached recursive direct eval reuses a single JSFunction and overwrites
    // its `context` field in place (preserving `scope_info()`). Match the
    // caller's ScopeInfo so an outer activation still unwinds to its own
    // activation's enclosing context instead of walking past it.
    return closure_scope().is_eval_scope() &&
           !outer_context->scope_info()->IsEmpty() &&
           context->scope_info() == outer_context->scope_info();
  };

  auto matches_ancestor_scope = [&](Tagged<Context> context) {
    if (context->scope_info()->IsEmpty()) return false;
    int context_id = context->scope_info()->UniqueIdInScript();
    for (std::optional<DebugScriptScope> scope = current_scope();
         scope.has_value(); scope = scope->parent()) {
      if (scope->needs_context() &&
          scope->unique_id_in_script() == context_id &&
          ContextMatchesScopeType(*scope, context)) {
        return true;
      }
      if (scope->scope_index() == closure_scope_index_) break;
    }
    return false;
  };

  // If the frame holds an inner context whose scope lies below
  // `current_scope()` (for example at a `Return` bytecode or while evaluating
  // a nested construct with an outer source position), unwind until `context_`
  // matches an ancestor scope within the paused function or its outer creation
  // context. If `context_` already belongs to an enclosing ancestor scope (such
  // as pausing before a nested context is pushed), the loop exits immediately.
  bool unwrapped = unwrapped_debug_evaluate_context_;
  for (Tagged<Context> current = *context_;;) {
    if (is_outer_context(current) ||
        (!unwrapped && matches_ancestor_scope(current))) {
      if (current != *context_) {
        context_ = handle(current, isolate_);
        if (unwrapped) unwrapped_debug_evaluate_context_ = true;
      }
      return;
    }
    if (IsNativeContext(current)) return;
    Tagged<Context> previous = current->previous();
    if (previous->IsDebugEvaluateContext()) unwrapped = true;
    current = UnwrapEvaluationContext(previous);
  }
}

// static
Tagged<Context> ScopeIterator::UnwrapEvaluationContext(
    Tagged<Context> context) {
  if (!context->IsDebugEvaluateContext()) return context;
  Tagged<Context> current = context;
  do {
    Tagged<Object> wrapped = current->GetNoCell(Context::WRAPPED_CONTEXT_INDEX);
    if (IsContext(wrapped)) {
      current = Cast<Context>(wrapped);
    } else {
      DCHECK(!current->previous().is_null());
      current = current->previous();
    }
  } while (current->IsDebugEvaluateContext());
  return current;
}

void ScopeIterator::UnwrapEvaluationContext() {
  if (context_->IsDebugEvaluateContext()) {
    unwrapped_debug_evaluate_context_ = true;
    context_ = handle(UnwrapEvaluationContext(*context_), isolate_);
  }
}

DirectHandle<JSObject> ScopeIterator::MaterializeScopeDetails() {
  // Calculate the size of the result.
  DirectHandle<FixedArray> details =
      isolate_->factory()->NewFixedArray(kScopeDetailsSize);
  // Fill in scope details.
  details->set(kScopeDetailsTypeIndex, Smi::FromInt(Type()));
  DirectHandle<JSObject> scope_object = ScopeObject(Mode::ALL);
  details->set(kScopeDetailsObjectIndex, *scope_object);
  if (Type() == ScopeTypeGlobal || Type() == ScopeTypeScript) {
    return isolate_->factory()->NewJSArrayWithElements(details);
  } else if (HasContext()) {
    DirectHandle<Object> closure_name = GetFunctionDebugName();
    details->set(kScopeDetailsNameIndex, *closure_name);
    details->set(kScopeDetailsStartPositionIndex,
                 Smi::FromInt(start_position()));
    details->set(kScopeDetailsEndPositionIndex, Smi::FromInt(end_position()));
    if (InInnerScope()) {
      details->set(kScopeDetailsFunctionIndex, *function_);
    }
  }
  return isolate_->factory()->NewJSArrayWithElements(details);
}

bool ScopeIterator::HasPositionInfo() {
  return HasScope() || !IsNativeContext(*context_);
}

int ScopeIterator::start_position() {
  if (HasScope()) return current_scope().start_position();
  if (IsNativeContext(*context_)) return 0;
  return context_->closure_context()->scope_info()->StartPosition();
}

int ScopeIterator::end_position() {
  if (HasScope()) return current_scope().end_position();
  if (IsNativeContext(*context_)) return 0;
  return context_->closure_context()->scope_info()->EndPosition();
}

bool ScopeIterator::DeclaresLocals(Mode mode) const {
  ScopeType type = Type();

  if (type == ScopeTypeWith) return mode == Mode::ALL;
  if (type == ScopeTypeGlobal) return mode == Mode::ALL;

  bool declares_local = false;
  auto visitor = [&](DirectHandle<String> name, DirectHandle<Object> value,
                     ScopeType scope_type) {
    declares_local = true;
    return true;
  };
  VisitScope(visitor, mode);
  return declares_local;
}

ScopeIterator::VariableInfo ScopeIterator::GetVariableInfo(Mode mode) const {
  ScopeType type = Type();

  // `with` and global scopes are backed by arbitrary objects. Consistent with
  // DeclaresLocals(), we treat them as having available variables when backed
  // by an active context.
  if (type == ScopeTypeWith) {
    if (mode != Mode::ALL) return VariableInfo::kEmpty;
    return HasContext() ? VariableInfo::kAvailable
                        : VariableInfo::kAllUnavailable;
  }
  if (type == ScopeTypeGlobal) {
    return mode == Mode::ALL ? VariableInfo::kAvailable : VariableInfo::kEmpty;
  }

  VariableInfo result = VariableInfo::kEmpty;
  auto visitor = [&](DirectHandle<String> name, DirectHandle<Object> value,
                     ScopeType scope_type) {
    // Keep in sync with ScopeObject(), which installs the "value unavailable"
    // accessor for these values.
    if (IsOptimizedOut(*value) || IsTdzHole(*value)) {
      result = VariableInfo::kAllUnavailable;
      return false;
    }
    result = VariableInfo::kAvailable;
    return true;
  };
  VisitScope(visitor, mode);
  return result;
}

bool ScopeIterator::ShouldIgnore() const {
  // Empty scopes are reported (e.g. so that they can be matched against
  // source maps), except for an empty script scope or eval scope. The latter
  // is also the root scope of wrapped functions and Function() functions.
  return (Type() == ScopeTypeScript ||
          (HasScope() && current_scope().scope_type() == EVAL_SCOPE)) &&
         !DeclaresLocals(Mode::ALL);
}

bool ScopeIterator::AdvanceToScopeNumber(int scope_number) {
  while (!Done() && ShouldIgnore()) Next();
  while (!Done() && scope_number > 0) {
    --scope_number;
    Next();
    while (!Done() && ShouldIgnore()) Next();
  }
  return scope_number == 0 && !Done();
}

bool ScopeIterator::InPausedFunctionScopes() const {
  if (function_.is_null() || !HasScope()) return false;
  // `function_` is only reset after Next() has moved past the closure scope,
  // so explicitly check that the closure scope is (an ancestor of) the current
  // scope.
  for (std::optional<DebugScriptScope> scope = current_scope();
       scope.has_value(); scope = scope->parent()) {
    if (scope->scope_index() == closure_scope_index_) return true;
  }
  return false;
}

bool ScopeIterator::ContextBelongsToCurrentScript() const {
  if (!HasScope()) return true;
  if (unwrapped_debug_evaluate_context_) return false;

  const bool closure_created_in_own_context =
      current_scope().is_script_scope() || current_scope().is_module_scope();

  // 1. While we are still inside the scopes of the paused function,
  // *context_ == UnwrapEvaluationContext(function_->context()) indicates that
  // none of the paused function's own contexts have been pushed yet (e.g.
  // pausing in a function before context allocation). Top-level script and
  // module functions are the exception because they execute directly within
  // their own ScriptContext / ModuleContext. Fall through to the caller/global
  // checks below so cached recursive direct evals (whose shared JSFunction
  // `context` may point to another activation) still reject caller contexts.
  if (InPausedFunctionScopes() && !closure_created_in_own_context &&
      *context_ == UnwrapEvaluationContext(function_->context())) {
    return false;
  }

  // 2. If the current script is a direct eval script, walk the caller's
  // ScopeInfo chain. If context_ matches the eval call site's ScopeInfo or any
  // enclosing caller scope, the runtime context chain has already unwound into
  // the caller script, so context_ does not belong to script_.
  if (script_->has_eval_from_scope_info()) {
    Tagged<ScopeInfo> eval_caller =
        Cast<ScopeInfo>(script_->eval_from_scope_info());
    while (true) {
      if (context_->scope_info() == eval_caller) return false;
      if (!eval_caller->HasOuterScopeInfo()) break;
      eval_caller = eval_caller->OuterScopeInfo();
    }
  }

  // 3. For any other inner scope, reaching a NativeContext, ScriptContext, or
  // ModuleContext means all runtime contexts allocated by the current script
  // have been unwound, unless current_scope() is itself the top-level script
  // or module scope.
  if (!closure_created_in_own_context &&
      (IsNativeContext(*context_) || context_->IsScriptContext() ||
       context_->IsModuleContext())) {
    return false;
  }

  return true;
}

bool ScopeIterator::HasContext() const {
  if (HasScope() && NeedsContext()) {
    // In rare cases we pause in a scope that doesn't have its context pushed
    // yet. E.g. when pausing in for-of loop headers (see
    // https://crbug.com/399002824).
    if (!ContextBelongsToCurrentScript()) return false;

    // Otherwise, context_ belongs to the same script as current_scope() and
    // we can detect a mismatched or not-yet-pushed context by comparing the
    // scope type and ID of the parsed scope and the runtime scope.
    if (!ContextMatchesScopeType(current_scope(), *context_) ||
        current_scope().unique_id_in_script() !=
            context_->scope_info()->UniqueIdInScript()) {
      return false;
    }
  }

  return !HasScope() || NeedsContext();
}

bool ScopeIterator::NeedsContext() const {
  const bool needs_context = current_scope().needs_context();

  // We try very hard to ensure that a function's context is already
  // available when we pause right at the beginning of that function.
  // This can be tricky when we pause via stack check or via
  // `BreakOnNextFunctionCall`, which happens normally in the middle of frame
  // construction and we have to "step into" the function first.
  //
  // We check this by ensuring that the current context is not the closure
  // context should the function need one. In that case the function has already
  // pushed the context and we are good.
  CHECK_IMPLIES(needs_context && current_scope_index_ == closure_scope_index_ &&
                    (current_scope().is_function_scope() ||
                     current_scope().is_eval_scope()) &&
                    !function_.is_null(),
                UnwrapEvaluationContext(function_->context()) != *context_);

  return needs_context;
}

void ScopeIterator::AdvanceOneContext() {
  DCHECK(!IsNativeContext(*context_));
  DCHECK(!context_->previous().is_null());
  context_ = handle(context_->previous(), isolate_);
}

void ScopeIterator::AdvanceScope() {
  DCHECK(HasScope());

  if (NeedsAndHasContext()) {
    // current_scope() needs a context so moving one scope up requires us to
    // also move up one context.
    AdvanceOneContext();
  }

  const DebugScriptScope origin = current_scope();
  for (std::optional<DebugScriptScope> parent = origin.parent();
       parent.has_value(); parent = parent->parent()) {
    current_scope_index_ = parent->scope_index();
    if (IsDebuggerVisibleParent(origin, *parent)) {
      return;
    }
    if (NeedsAndHasContext()) {
      AdvanceOneContext();
    }
  }

  if (std::optional<DebugScriptScope> outer =
          FindEvalOuterScope(isolate_, script_)) {
    // The root scope of the paused script is either the closure scope itself
    // or one of its ancestors, so we have left the paused function by now.
    // Reset `function_` right away: `closure_scope_index_` indexes into the
    // paused script's scope tree, so comparing it with `current_scope_index_`
    // in the caller's script tree is meaningless (e.g. both are 0 when
    // pausing in the top-level code of a direct eval called from another
    // eval's top-level code).
    // Do not skip `outer` if `outer->is_hidden()` is true: like
    // `TryParseAndRetrieveScopes()`, `FindEvalOuterScope()` lands on the
    // innermost scope at the eval call site (such as the outer block scope
    // of a `for (let ...)` loop when eval is called in the initializer).
    function_ = Handle<JSFunction>();
    script_ =
        handle(Cast<Script>(script_->eval_from_shared()->script()), isolate_);
    debug_scope_info_ = handle(*outer->info(), isolate_);
    current_scope_index_ = outer->scope_index();
  } else {
    // We left the root of the outermost scope tree we can reach (e.g. the
    // root of an indirect eval, a `new Function` or a wrapped function).
    // Continue with the runtime context chain.
    current_scope_index_ = -1;
  }
}

void ScopeIterator::AdvanceContext() { AdvanceOneContext(); }

void ScopeIterator::Next() {
  DCHECK(!Done());

  ScopeType scope_type = Type();

  if (scope_type == ScopeTypeGlobal) {
    // The global scope is always the last in the chain.
    DCHECK(IsNativeContext(*context_));
    context_ = Handle<Context>();
    DCHECK(Done());
    return;
  }

  bool leaving_closure = current_scope_index_ == closure_scope_index_;

  if (scope_type == ScopeTypeScript) {
    DCHECK_IMPLIES(HasScope(), current_scope().is_script_scope());
    seen_script_scope_ = true;
    context_ = handle(context_->native_context(), isolate_);
    current_scope_index_ = -1;
  } else if (HasScope()) {
    AdvanceScope();
  } else {
    AdvanceContext();
  }

  UnwrapEvaluationContext();

  DCHECK_IMPLIES(HasScope() && NeedsAndHasContext(),
                 current_scope().unique_id_in_script() ==
                     context_->scope_info()->UniqueIdInScript());

  if (leaving_closure) function_ = Handle<JSFunction>();
}

// Return the type of the current scope.
ScopeIterator::ScopeType ScopeIterator::Type() const {
  DCHECK(!Done());
  if (HasScope()) {
    switch (current_scope().scope_type()) {
      case FUNCTION_SCOPE:
        DCHECK_IMPLIES(NeedsAndHasContext(),
                       context_->IsFunctionContext() ||
                           context_->IsDebugEvaluateContext());
        return InInnerScope() ? ScopeTypeLocal : ScopeTypeClosure;
      case MODULE_SCOPE:
        DCHECK_IMPLIES(NeedsAndHasContext(), context_->IsModuleContext());
        return ScopeTypeModule;
      case SCRIPT_SCOPE:
      case REPL_MODE_SCOPE:
        DCHECK_IMPLIES(NeedsAndHasContext(), context_->IsScriptContext() ||
                                                 IsNativeContext(*context_));
        return ScopeTypeScript;
      case WITH_SCOPE:
        DCHECK_IMPLIES(NeedsAndHasContext(), context_->IsWithContext());
        return ScopeTypeWith;
      case CATCH_SCOPE:
        DCHECK_IMPLIES(NeedsAndHasContext(), context_->IsCatchContext());
        return ScopeTypeCatch;
      case BLOCK_SCOPE:
      case CLASS_SCOPE:
        DCHECK_IMPLIES(NeedsAndHasContext(), context_->IsBlockContext());
        return ScopeTypeBlock;
      case EVAL_SCOPE:
        DCHECK_IMPLIES(NeedsAndHasContext(), context_->IsEvalContext());
        return InInnerScope() ? ScopeTypeEval : ScopeTypeClosure;
      case SHADOW_REALM_SCOPE:
        DCHECK_IMPLIES(NeedsAndHasContext(), IsNativeContext(*context_));
        // TODO(v8:11989): New ScopeType for ShadowRealms?
        return ScopeTypeScript;
    }
    UNREACHABLE();
  }
  if (IsNativeContext(*context_)) {
    DCHECK(IsJSGlobalObject(context_->global_object()));
    // If we are at the native context and have not yet seen script scope,
    // fake it.
    return seen_script_scope_ ? ScopeTypeGlobal : ScopeTypeScript;
  }
  if (context_->IsFunctionContext() || context_->IsEvalContext() ||
      context_->IsDebugEvaluateContext()) {
    return ScopeTypeClosure;
  }
  if (context_->IsCatchContext()) {
    return ScopeTypeCatch;
  }
  if (context_->IsBlockContext()) {
    return ScopeTypeBlock;
  }
  if (context_->IsModuleContext()) {
    return ScopeTypeModule;
  }
  if (context_->IsScriptContext()) {
    return ScopeTypeScript;
  }
  DCHECK(context_->IsWithContext());
  return ScopeTypeWith;
}

Handle<JSObject> ScopeIterator::ScopeObject(Mode mode) {
  DCHECK(!Done());

  ScopeType type = Type();
  if (type == ScopeTypeGlobal) {
    DCHECK_EQ(Mode::ALL, mode);
    return handle(context_->global_proxy(), isolate_);
  }
  if (type == ScopeTypeWith) {
    DCHECK_EQ(Mode::ALL, mode);
    if (!HasContext()) {
      return isolate_->factory()->NewSlowJSObjectWithNullProto();
    }
    return WithContextExtension();
  }

  Handle<JSObject> scope = isolate_->factory()->NewSlowJSObjectWithNullProto();
  auto visitor = [=, this](DirectHandle<String> name,
                           DirectHandle<Object> value, ScopeType scope_type) {
#ifdef V8_ENABLE_TDZ_HOLE
    DCHECK(!IsTheHole(*value));
#endif
    DCHECK(!IsStaleRegister(*value));
    if (IsOptimizedOut(*value)) {
      JSObject::SetAccessor(
          scope, name, isolate_->factory()->value_unavailable_accessor(), NONE)
          .Check();
    } else if (IsTdzHole(*value)) {
      const bool is_overriden_repl_let =
          scope_type == ScopeTypeScript &&
          JSReceiver::HasOwnProperty(isolate_, scope, name).FromMaybe(true);
      if (!is_overriden_repl_let) {
        // We also use the hole to represent overridden let-declarations via
        // REPL mode in a script context. Don't install the unavailable accessor
        // in that case.
        JSObject::SetAccessor(scope, name,
                              isolate_->factory()->value_unavailable_accessor(),
                              NONE)
            .Check();
      }
    } else {
      // Overwrite properties. Sometimes names in the same scope can collide,
      // e.g. with extension objects introduced via local eval.
      JSReceiver::CreateDataProperty(isolate_, scope, name, value,
                                     Just(ShouldThrow::kDontThrow))
          .Check();
    }
    return false;
  };

  VisitScope(visitor, mode);
  return scope;
}

void ScopeIterator::VisitScope(const Visitor& visitor, Mode mode) const {
  switch (Type()) {
    case ScopeTypeLocal:
    case ScopeTypeClosure:
    case ScopeTypeCatch:
    case ScopeTypeBlock:
    case ScopeTypeEval:
      return VisitLocalScope(visitor, mode, Type());
    case ScopeTypeModule:
      if (HasScope()) {
        return VisitLocalScope(visitor, mode, Type());
      }
      DCHECK_EQ(Mode::ALL, mode);
      return VisitModuleScope(visitor);
    case ScopeTypeScript:
      DCHECK_EQ(Mode::ALL, mode);
      return VisitScriptScope(visitor);
    case ScopeTypeWith:
    case ScopeTypeGlobal:
      UNREACHABLE();
  }
}

bool ScopeIterator::SetVariableValue(Handle<String> name,
                                     DirectHandle<Object> value) {
  DCHECK(!Done());
  name = isolate_->factory()->InternalizeString(name);
  // Synthetic variables are compiler-introduced and not exposed to the user, so
  // they may carry values outside the JSAny type and must not be overwritten.
  if (ScopeInfo::VariableIsSynthetic(*name)) return false;
  switch (Type()) {
    case ScopeTypeGlobal:
    case ScopeTypeWith:
      break;

    case ScopeTypeEval:
    case ScopeTypeBlock:
    case ScopeTypeCatch:
    case ScopeTypeModule:
      if (HasScope()) {
        if (SetLocalVariableValue(name, value)) return true;
      } else {
        if (Type() == ScopeTypeModule && SetModuleVariableValue(name, value)) {
          return true;
        }
        if (SetContextVariableValue(name, value)) return true;
      }
      // The varblock scope of a sloppy function with non-simple parameters
      // can hold eval-introduced variables on its context extension object.
      // Mirror VisitLocalScope, which lists them.
      if (HasContext() && context_->scope_info()->SloppyEvalCanExtendVars()) {
        return SetContextExtensionValue(name, value);
      }
      return false;

    case ScopeTypeLocal:
    case ScopeTypeClosure:
      if (HasScope()) {
        if (SetLocalVariableValue(name, value)) return true;
        if (!HasContext()) return false;
      } else {
        DCHECK_EQ(ScopeTypeClosure, Type());
        if (SetContextVariableValue(name, value)) return true;
      }
      // The above functions only set variables statically declared in the
      // function. There may be eval-introduced variables. Check them in
      // SetContextExtensionValue.
      return SetContextExtensionValue(name, value);

    case ScopeTypeScript:
      return SetScriptVariableValue(name, value);
  }
  return false;
}

bool ScopeIterator::ClosureScopeHasThisReference() const {
  // closure_scope_index_ can be -1 if parsing failed.
  return closure_scope_index_ != -1 &&
         !closure_scope().has_this_declaration() &&
         closure_scope().has_this_reference();
}

#ifdef DEBUG
// Debug print of the content of the current scope.
void ScopeIterator::DebugPrint() {
  StdoutStream os;
  DCHECK(!Done());
  switch (Type()) {
    case ScopeIterator::ScopeTypeGlobal:
      os << "Global:\n";
      Print(*context_, os);
      break;

    case ScopeIterator::ScopeTypeLocal: {
      os << "Local:\n";
      if (HasContext()) {
        Print(*context_, os);
        if (context_->has_extension()) {
          DirectHandle<HeapObject> extension(context_->extension(), isolate_);
          DCHECK(IsJSContextExtensionObject(*extension));
          Print(*extension, os);
        }
      }
      break;
    }

    case ScopeIterator::ScopeTypeWith:
      os << "With:\n";
      if (HasContext()) {
        Print(context_->extension(), os);
      }
      break;

    case ScopeIterator::ScopeTypeCatch:
      os << "Catch:\n";
      if (HasContext()) {
        Print(context_->extension(), os);
        Print(context_->GetNoCell(Context::THROWN_OBJECT_INDEX), os);
      }
      break;

    case ScopeIterator::ScopeTypeClosure:
      os << "Closure:\n";
      if (HasContext()) {
        Print(*context_, os);
        if (context_->has_extension()) {
          DirectHandle<HeapObject> extension(context_->extension(), isolate_);
          DCHECK(IsJSContextExtensionObject(*extension));
          Print(*extension, os);
        }
      }
      break;

    case ScopeIterator::ScopeTypeScript:
      os << "Script:\n";
      Print(context_->native_context()->script_context_table(), os);
      break;

    default:
      UNREACHABLE();
  }
  PrintF("\n");
}
#endif

int ScopeIterator::GetSourcePosition() const {
  if (frame_inspector_) {
    return frame_inspector_->GetSourcePosition();
  } else {
    DCHECK(!generator_.is_null());
    SharedFunctionInfo::EnsureSourcePositionsAvailable(
        isolate_, direct_handle(generator_->function()->shared(), isolate_));
    return generator_->source_position(isolate_);
  }
}

bool ScopeIterator::IsLocalInTdz(const DebugVariableInfo& var,
                                 Tagged<Object> value) const {
  if (IsTheHole(value) || IsTdzHole(value)) return true;
  // When hole initialization is elided (var.is_hole_initialization_elided),
  // the stack register holds `undefined` before the declaration runs instead
  // of an actual TdzHole. In that case we intentionally use the lightweight
  // static GetSourcePosition() <= var.initializer_position heuristic rather
  // than scanning BytecodeArray and SourcePositionTable in the debugger. In
  // multi-binding destructuring declarations (`let [a, b = (debugger, 2)] =
  // [undefined]`), ParserBase::ParseVariableDeclarations assigns the end
  // position of the entire declaration as initializer_position for all
  // bindings in the pattern, so earlier bindings initialized to `undefined`
  // conservatively appear unavailable (<value unavailable>) on read-side
  // scope inspection while paused mid-declaration until the declaration
  // finishes. We consider this edge case working as intended.
  if (var.is_hole_initialization_elided && IsUndefined(value) &&
      var.initializer_position != kNoSourcePosition &&
      GetSourcePosition() != kNoSourcePosition &&
      GetSourcePosition() <= var.initializer_position) {
    return true;
  }
  return false;
}

void ScopeIterator::VisitScriptScope(const Visitor& visitor) const {
  DirectHandle<ScriptContextTable> script_contexts(
      context_->native_context()->script_context_table(), isolate_);

  // Skip the first script since that just declares 'this'.
  const uint32_t len = script_contexts->length(kAcquireLoad).value();
  for (uint32_t i = 1; i < len; i++) {
    DirectHandle<Context> context(script_contexts->get(i), isolate_);
    DirectHandle<ScopeInfo> scope_info(context->scope_info(), isolate_);
    if (VisitContextLocals(visitor, scope_info, context, ScopeTypeScript)) {
      return;
    }
  }
}

void ScopeIterator::VisitModuleScope(const Visitor& visitor) const {
  DCHECK(context_->IsModuleContext());

  DirectHandle<ScopeInfo> scope_info(context_->scope_info(), isolate_);
  if (VisitContextLocals(visitor, scope_info, context_, ScopeTypeModule)) {
    return;
  }

  int module_variable_count = scope_info->ModuleVariableCount();

  DirectHandle<SourceTextModule> module(context_->module(), isolate_);

  for (int i = 0; i < module_variable_count; ++i) {
    int index;
    Handle<String> name;
    {
      Tagged<String> raw_name;
      scope_info->ModuleVariable(i, &raw_name, &index);
      if (ScopeInfo::VariableIsSynthetic(raw_name)) continue;
      name = handle(raw_name, isolate_);
    }
    Handle<Object> value =
        SourceTextModule::LoadVariable(isolate_, module, index);

    if (visitor(name, value, ScopeTypeModule)) return;
  }
}

bool ScopeIterator::VisitContextLocals(const Visitor& visitor,
                                       DirectHandle<ScopeInfo> scope_info,
                                       DirectHandle<Context> context,
                                       ScopeType scope_type) const {
  // Fill all context locals to the context extension.
  for (auto it : ScopeInfo::IterateLocalNames(scope_info)) {
    Handle<String> name(it->name(), isolate_);
    if (ScopeInfo::VariableIsSynthetic(*name)) continue;
    int context_index = scope_info->ContextHeaderLength() + it->index();
    Handle<Object> value = indirect_handle(
        Context::Get(context, context_index, isolate_), isolate_);
    if (visitor(name, value, scope_type)) return true;
  }
  return false;
}

bool ScopeIterator::VisitLocals(const Visitor& visitor, Mode mode,
                                ScopeType scope_type) const {
  if (mode == Mode::STACK && current_scope().has_this_declaration()) {
    DCHECK(InInnerScope());
    // TODO(bmeurer): We should refactor the general variable lookup
    // around "this", since the current way is rather hacky when the
    // receiver is context-allocated.
    auto [this_alloc, this_index] = current_scope().receiver_info();
    Handle<Object> receiver;
    if (this_alloc == VariableAllocationInfo::CONTEXT) {
      if (HasContext() && this_index >= 0 &&
          context_->scope_info()->ReceiverContextSlotIndex() == this_index) {
        CHECK_LT(static_cast<unsigned>(this_index),
                 static_cast<unsigned>(context_->length()));
        receiver = indirect_handle(Context::Get(context_, this_index, isolate_),
                                   isolate_);
      } else {
        receiver = isolate_->factory()->optimized_out();
      }
    } else {
      receiver = frame_inspector_ == nullptr
                     ? handle(generator_->receiver(), isolate_)
                     : frame_inspector_->GetReceiver();
    }
    if (visitor(isolate_->factory()->this_string(), receiver, scope_type)) {
      return true;
    }
  }

  if (current_scope().has_function_variable()) {
    auto [fn_alloc, fn_index] = current_scope().function_variable_info();
    if (mode != Mode::STACK || fn_alloc != VariableAllocationInfo::CONTEXT) {
      DirectHandle<InternalizedString> name(
          current_scope().function_variable_name(), isolate_);
      Handle<Object> function_value;
      if (InInnerScope()) {
        function_value = frame_inspector_ == nullptr
                             ? function_
                             : frame_inspector_->GetFunction();
      } else if (fn_alloc == VariableAllocationInfo::CONTEXT && HasContext() &&
                 fn_index >= 0 &&
                 context_->scope_info()->FunctionContextSlotIndex(*name) ==
                     fn_index) {
        CHECK_LT(static_cast<unsigned>(fn_index),
                 static_cast<unsigned>(context_->length()));
        function_value = indirect_handle(
            Context::Get(context_, fn_index, isolate_), isolate_);
      } else {
        function_value = isolate_->factory()->optimized_out();
      }
      if (visitor(name, function_value, scope_type)) return true;
    }
  }

  DebugScriptScope scope = current_scope();
  auto [args_alloc, args_index] = scope.arguments_info();
  for (int i = 0; i < scope.variable_count(); ++i) {
    DebugVariableInfo var = scope.variable(i);
    // Create a handle for the name right away: computing the value below can
    // allocate (e.g. Context::Get boxing a double ContextCell), and the GC may
    // move the string.
    DirectHandle<InternalizedString> name(var.name, isolate_);
    if (var.is_synthetic) {
      // We want to materialize "new.target" for debug-evaluate.
      if (mode != Mode::STACK ||
          !name->Equals(*isolate_->factory()->dot_new_target_string())) {
        continue;
      }
    }

    int index = var.index;
    Handle<Object> value;
    switch (var.location) {
      case VariableLocation::LOOKUP:
        UNREACHABLE();

      case VariableLocation::REPL_GLOBAL:
        // REPL declared variables are ignored for now.
      case VariableLocation::UNALLOCATED:
        continue;

      case VariableLocation::PARAMETER: {
        if (!InInnerScope()) {
          value = isolate_->factory()->optimized_out();
        } else if (frame_inspector_ == nullptr) {
          // Get the variable from the suspended generator.
          DCHECK(!generator_.is_null());
          Tagged<FixedArray> parameters_and_registers =
              generator_->parameters_and_registers();
          CHECK_GE(index, 0);
          CHECK_LT(static_cast<uint32_t>(index),
                   parameters_and_registers->length().value());
          value = handle(parameters_and_registers->get(index), isolate_);
        } else if (var.is_receiver) {
          value = frame_inspector_->GetReceiver();
        } else {
          value = frame_inspector_->GetParameter(index);
        }
        break;
      }

      case VariableLocation::LOCAL:
        if (!InInnerScope()) {
          value = isolate_->factory()->optimized_out();
        } else if (frame_inspector_ == nullptr) {
          // Get the variable from the suspended generator.
          DCHECK(!generator_.is_null());
          Tagged<FixedArray> parameters_and_registers =
              generator_->parameters_and_registers();
          int parameter_count =
              function_->shared()->scope_info()->ParameterCount();
          index += parameter_count;
          CHECK_GE(index, 0);
          CHECK_LT(static_cast<uint32_t>(index),
                   parameters_and_registers->length().value());
          value = handle(parameters_and_registers->get(index), isolate_);
          if (IsStaleRegister(*value)) {
            value = isolate_->factory()->optimized_out();
          } else if (IsLocalInTdz(var, *value)) {
            value = isolate_->factory()->tdz_hole_value();
          }
        } else {
          value = frame_inspector_->GetExpression(index);
          if (IsStaleRegister(*value)) {
            value = isolate_->factory()->optimized_out();
          }
          if (IsOptimizedOut(*value)) {
            // We'll rematerialize this later.
            if (args_alloc == VariableAllocationInfo::STACK &&
                args_index == var.index) {
              continue;
            }
          } else if (IsLocalInTdz(var, *value)) {
            // Variables that are `undefined` could also mean an elided hole
            // write. We explicitly check the static scope information if we
            // are currently stopped before the variable is actually initialized
            // which means we are in the middle of that var's TDZ.
            value = isolate_->factory()->tdz_hole_value();
          }
        }
        break;

      case VariableLocation::CONTEXT: {
        if (mode == Mode::STACK) continue;
        if (!HasContext()) {
          // If the context was not yet pushed we report the variable as
          // unavailable.
          value = isolate_->factory()->tdz_hole_value();
          break;
        }
        int slot_index = context_->scope_info()->ContextSlotIndex(*name);
        if (slot_index < 0 || slot_index != index) {
          value = isolate_->factory()->optimized_out();
          break;
        }
        // Context::get() only DCHECKs the index. Make sure a context that is
        // out of sync with the parsed scope can't cause an out-of-bounds read.
        CHECK_LT(static_cast<unsigned>(index),
                 static_cast<unsigned>(context_->length()));
        value =
            indirect_handle(Context::Get(context_, index, isolate_), isolate_);
        break;
      }

      case VariableLocation::MODULE: {
        if (mode == Mode::STACK) continue;
        if (!HasContext()) {
          value = isolate_->factory()->optimized_out();
          break;
        }
        // if (var->IsExport()) continue;
        DirectHandle<SourceTextModule> module(context_->module(), isolate_);
        value = SourceTextModule::LoadVariable(isolate_, module, var.index);
        break;
      }
    }

    if (visitor(name, value, scope_type)) {
      return true;
    }
  }
  return false;
}

// Retrieve the with-context extension object. If the extension object is
// a proxy, return an empty object.
Handle<JSObject> ScopeIterator::WithContextExtension() {
  CHECK(context_->IsWithContext());
  if (!IsJSObject(context_->extension_receiver())) {
    DCHECK(IsJSProxy(context_->extension_receiver()) ||
           IsWasmObject(context_->extension_receiver()));
    return isolate_->factory()->NewSlowJSObjectWithNullProto();
  }
  return handle(Cast<JSObject>(context_->extension_receiver()), isolate_);
}

// Create a plain JSObject which materializes the block scope for the specified
// block context.
void ScopeIterator::VisitLocalScope(const Visitor& visitor, Mode mode,
                                    ScopeType scope_type) const {
  if (HasScope()) {
    if (VisitLocals(visitor, mode, scope_type)) return;
    if (mode == Mode::STACK && Type() == ScopeTypeLocal) {
      // Hide |this| in arrow functions that may be embedded in other functions
      // but don't force |this| to be context-allocated. Otherwise we'd find the
      // wrong |this| value.
      if (!closure_scope().has_this_declaration() &&
          !closure_scope().has_this_reference()) {
        if (visitor(isolate_->factory()->this_string(),
                    isolate_->factory()->undefined_value(), scope_type)) {
          return;
        }
      }
      // Add |arguments| to the function scope even if it wasn't used.
      // Currently we don't yet support materializing the arguments object of
      // suspended generators. We'd need to read the arguments out from the
      // suspended generator rather than from an activation as
      // FunctionGetArguments does.
      if (frame_inspector_ != nullptr && !closure_scope().is_arrow_scope()) {
        auto [args_alloc, args_index] = closure_scope().arguments_info();
        bool arguments_optimized_out = false;
        if (args_alloc == VariableAllocationInfo::NONE) {
          for (int i = 0; i < closure_scope().variable_count(); ++i) {
            DebugVariableInfo var = closure_scope().variable(i);
            if (var.name == *isolate_->factory()->arguments_string()) {
              if (var.mode == VariableMode::kVar &&
                  var.location == VariableLocation::UNALLOCATED) {
                arguments_optimized_out = true;
              }
              break;
            }
          }
        }
        JavaScriptFrame* frame = GetFrame();
        if (!arguments_optimized_out &&
            args_alloc == VariableAllocationInfo::STACK) {
          Tagged<Object> arguments_value =
              *frame_inspector_->GetExpression(args_index);
          arguments_optimized_out = IsOptimizedOut(arguments_value) ||
                                    IsStaleRegister(arguments_value);
        }

        if (arguments_optimized_out) {
          Handle<JSObject> arguments = Accessors::FunctionGetArguments(
              frame, frame_inspector_->inlined_jsframe_index());
          if (visitor(isolate_->factory()->arguments_string(), arguments,
                      scope_type)) {
            return;
          }
        }
      }
    }
  } else {
    DCHECK_EQ(Mode::ALL, mode);
    DirectHandle<ScopeInfo> scope_info(context_->scope_info(), isolate_);
    if (VisitContextLocals(visitor, scope_info, context_, scope_type)) return;
  }

  if (mode == Mode::ALL && HasContext()) {
    DCHECK(!context_->IsScriptContext());
    DCHECK(!IsNativeContext(*context_));
    DCHECK(!context_->IsWithContext());
    if (!context_->scope_info()->SloppyEvalCanExtendVars()) return;
    if (context_->extension_object().is_null()) return;
    DirectHandle<JSObject> extension(context_->extension_object(), isolate_);
    DirectHandle<FixedArray> keys =
        KeyAccumulator::GetKeys(isolate_, extension,
                                KeyCollectionMode::kOwnOnly, ENUMERABLE_STRINGS,
                                GetKeysConversion::kConvertToString, false,
                                true)
            .ToHandleChecked();

    const uint32_t keys_len = keys->length().value();
    for (uint32_t i = 0; i < keys_len; i++) {
      // Names of variables introduced by eval are strings.
      DCHECK(IsString(keys->get(i)));
      Handle<String> key(Cast<String>(keys->get(i)), isolate_);
      Handle<Object> value =
          JSReceiver::GetDataProperty(isolate_, extension, key);
      if (visitor(key, value, scope_type)) return;
    }
  }
}

bool ScopeIterator::SetLocalVariableValue(DirectHandle<String> variable_name,
                                          DirectHandle<Object> new_value) {
  Tagged<InternalizedString> internalized_name =
      CheckedCast<InternalizedString>(*variable_name);
  DebugScriptScope scope = current_scope();
  for (int i = 0; i < scope.variable_count(); ++i) {
    DebugVariableInfo var = scope.variable(i);
    if (var.name == internalized_name) {
      int index = var.index;
      switch (var.location) {
        case VariableLocation::LOOKUP:
        case VariableLocation::UNALLOCATED:
          // Drop assignments to unallocated locals.
          return false;

        case VariableLocation::REPL_GLOBAL:
          // Assignments to REPL declared variables are ignored for now.
          return false;

        case VariableLocation::PARAMETER: {
          if (!InInnerScope() || var.is_receiver) return false;
          DCHECK_EQ(var.mode, VariableMode::kVar);
          if (frame_inspector_ == nullptr) {
            // Set the variable in the suspended generator.
            DCHECK(!generator_.is_null());
            DirectHandle<FixedArray> parameters_and_registers(
                generator_->parameters_and_registers(), isolate_);
            CHECK_GE(index, 0);
            CHECK_LT(static_cast<uint32_t>(index),
                     parameters_and_registers->length().value());
            parameters_and_registers->set(index, *new_value);
          } else {
            JavaScriptFrame* frame = GetFrame();
            if (!frame->is_unoptimized()) return false;

            SBXCHECK_GE(index, 0);
            frame->SetParameterValue(index, *new_value);
          }
          return true;
        }

        case VariableLocation::LOCAL:
          if (!InInnerScope()) return false;
          if (frame_inspector_ == nullptr) {
            // Set the variable in the suspended generator.
            DCHECK(!generator_.is_null());
            int parameter_count =
                function_->shared()->scope_info()->ParameterCount();
            index += parameter_count;
            DirectHandle<FixedArray> parameters_and_registers(
                generator_->parameters_and_registers(), isolate_);
            CHECK_GE(index, 0);
            CHECK_LT(static_cast<uint32_t>(index),
                     parameters_and_registers->length().value());
            Tagged<Object> current_val = parameters_and_registers->get(index);
            // Intentional: SetLocalVariableValue intentionally checks only
            // actual hole values (IsTheHole / IsTdzHole) and does not call
            // IsLocalInTdz:
            // 1. Context, script, and module lexical slots never elide TdzHole
            //    initialization, and writing over TdzHole via Context::Set
            //    would wrap a kNotAssigned (NoCell) slot in a ContextCell
            //    (leaking a raw ContextCell to JS).
            // 2. Stack and suspended-generator VariableLocation::LOCAL
            //    registers only emit TdzHole when a path before or across the
            //    initializer can read the register
            //    (Variable::binding_needs_init()); otherwise TdzHole
            //    initialization is elided and the register holds `undefined`
            //    until the initializer runs.
            // 3. Calling IsLocalInTdz here falsely rejected valid debugger
            //    writes to already-initialized `undefined` locals (such as in
            //    switch scopes where initializer_position is kMaxInt, or
            //    earlier bindings in multi-binding destructuring declarations
            //    where initializer_position is the end of the declaration).
            // 4. Working as intended (WAI): While overwriting `undefined` with
            //    another value in an elided-TDZ register via
            //    SetLocalVariableValue is theoretically observable (e.g. to a
            //    subsequent debugger read via VisitLocals /
            //    DebugEvaluate::Local before the initializer runs, since
            //    IsLocalInTdz only checks IsUndefined(value)), it cannot
            //    violate VM, compiler, deoptimization, or ContextCell
            //    invariants and is overwritten when the initializer executes.
            //    We intentionally do not care about this edge case and consider
            //    it working as intended.
            if (IsOptimizedOut(current_val) || IsStaleRegister(current_val)) {
              return false;
            }
            if (IsTheHole(current_val) || IsTdzHole(current_val)) {
              return false;
            }
            parameters_and_registers->set(index, *new_value);
          } else {
            // Set the variable on the stack.
            JavaScriptFrame* frame = GetFrame();
            if (!frame->is_unoptimized()) return false;

            UnoptimizedJSFrame* unoptimized_frame =
                UnoptimizedJSFrame::cast(frame);
            // Bound by the BytecodeArray's trusted register_count() in addition
            // to ComputeExpressionsCount(), because ComputeExpressionsCount()
            // spans down to sp() and includes alignment padding and outgoing
            // call/API frame slots.
            SBXCHECK_GE(index, 0);
            SBXCHECK_LT(
                index, unoptimized_frame->GetBytecodeArray()->register_count());
            SBXCHECK_LT(index, unoptimized_frame->ComputeExpressionsCount());
            DirectHandle<Object> current_val =
                frame_inspector_->GetExpression(index);
            if (IsOptimizedOut(*current_val) || IsStaleRegister(*current_val)) {
              return false;
            }
            // Intentional: As explained above, check only actual hole values
            // for stack registers.
            if (IsTheHole(*current_val) || IsTdzHole(*current_val)) {
              return false;
            }
            unoptimized_frame->SetExpression(index, *new_value);
          }
          return true;

        case VariableLocation::CONTEXT: {
          if (!HasContext()) return false;
          // We know of at least one open bug where the context and scope chain
          // don't match (https://crbug.com/753338).
          // Skip the write if the context's ScopeInfo doesn't know anything
          // about this variable.
          VariableLookupResult lookup_result;
          int slot_index = context_->scope_info()->ContextSlotIndex(
              *variable_name, &lookup_result);
          if (slot_index < 0 || slot_index != index) {
            return false;
          }
          CHECK_LT(static_cast<unsigned>(index),
                   static_cast<unsigned>(context_->length()));
          if (context_->IsElementTdzHole(index)) return false;
          Context::Set(context_, index, new_value, isolate_);
          if (lookup_result.maybe_assigned_flag == kNotAssigned) {
            // Mutating a kNotAssigned context slot via the debugger invalidates
            // compiler assumptions that kNotAssigned slots are immutable.
            isolate_->MarkContextSlotNotAssignedIsUnreliable();
          }
          return true;
        }

        case VariableLocation::MODULE: {
          if (!HasContext() || !var.is_export()) return false;
          DirectHandle<SourceTextModule> module(context_->module(), isolate_);
          Tagged<Object> current_val = module->GetCell(var.index)->value();
          if (IsTheHole(current_val) || IsTdzHole(current_val)) return false;
          SourceTextModule::StoreVariable(module, var.index, new_value);
          return true;
        }
      }
      UNREACHABLE();
    }
  }

  return false;
}

bool ScopeIterator::SetContextExtensionValue(DirectHandle<String> variable_name,
                                             DirectHandle<Object> new_value) {
  if (!context_->has_extension()) return false;

  DCHECK(IsJSContextExtensionObject(context_->extension_object()));
  DirectHandle<JSObject> ext(context_->extension_object(), isolate_);
  LookupIterator it(isolate_, ext, variable_name, LookupIterator::OWN);
  Maybe<bool> maybe = JSReceiver::HasProperty(&it);
  DCHECK(maybe.IsJust());
  if (!maybe.FromJust()) return false;

  CHECK(Object::SetDataProperty(&it, new_value).ToChecked());
  return true;
}

bool ScopeIterator::SetContextVariableValue(DirectHandle<String> variable_name,
                                            DirectHandle<Object> new_value) {
  VariableLookupResult lookup_result;
  int slot_index =
      context_->scope_info()->ContextSlotIndex(*variable_name, &lookup_result);
  if (slot_index < 0) return false;
  CHECK_LT(static_cast<unsigned>(slot_index),
           static_cast<unsigned>(context_->length()));
  if (context_->IsElementTdzHole(slot_index)) return false;
  Context::Set(context_, slot_index, new_value, isolate_);
  if (lookup_result.maybe_assigned_flag == kNotAssigned) {
    // Mutating a kNotAssigned context slot via the debugger invalidates
    // compiler assumptions that kNotAssigned slots are immutable.
    isolate_->MarkContextSlotNotAssignedIsUnreliable();
  }
  return true;
}

bool ScopeIterator::SetModuleVariableValue(DirectHandle<String> variable_name,
                                           DirectHandle<Object> new_value) {
  DisallowGarbageCollection no_gc;
  int cell_index;
  VariableMode mode;
  InitializationFlag init_flag;
  MaybeAssignedFlag maybe_assigned_flag;
  cell_index = context_->scope_info()->ModuleIndex(
      *variable_name, &mode, &init_flag, &maybe_assigned_flag);

  // Setting imports is currently not supported.
  if (SourceTextModuleDescriptor::GetCellIndexKind(cell_index) !=
      SourceTextModuleDescriptor::kExport) {
    return false;
  }

  DirectHandle<SourceTextModule> module(context_->module(), isolate_);
  Tagged<Object> current_val = module->GetCell(cell_index)->value();
  if (IsTheHole(current_val) || IsTdzHole(current_val)) return false;
  SourceTextModule::StoreVariable(module, cell_index, new_value);
  return true;
}

bool ScopeIterator::SetScriptVariableValue(DirectHandle<String> variable_name,
                                           DirectHandle<Object> new_value) {
  DirectHandle<ScriptContextTable> script_contexts(
      context_->native_context()->script_context_table(), isolate_);
  VariableLookupResult lookup_result;
  if (script_contexts->Lookup(variable_name, &lookup_result)) {
    DirectHandle<Context> script_context(
        script_contexts->get(lookup_result.context_index), isolate_);
    CHECK_LT(static_cast<unsigned>(lookup_result.slot_index),
             static_cast<unsigned>(script_context->length()));
    if (script_context->IsElementTdzHole(lookup_result.slot_index)) {
      return false;
    }
    Context::Set(script_context, lookup_result.slot_index, new_value, isolate_);
    if (lookup_result.maybe_assigned_flag == kNotAssigned) {
      // Mutating a kNotAssigned context slot via the debugger invalidates
      // compiler assumptions that kNotAssigned slots are immutable.
      isolate_->MarkContextSlotNotAssignedIsUnreliable();
    }
    return true;
  }

  return false;
}

}  // namespace internal
}  // namespace v8

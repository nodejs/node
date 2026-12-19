---
name: v8/inspector-side-effect-and-termination
description: Keep throwOnSideEffect post-processing inside a non-nested SideEffectCheckScope, and stop calling V8 APIs once execution is terminating.
rubric: correctness
severity: should_fix
citations:
  - path: src/debug/debug.cc
    quote: >-
      DCHECK_EQ(isolate_->debug_execution_mode(), DebugInfo::kBreakpoints);
  - path: include/v8-exception.h
    quote: >-
      If CanContinue returns false, the correct action is to perform any C++
      cleanup needed and then return.
  - path: src/api/api-inl.h
    quote: >-
      i_isolate->clear_internal_exception();
---

**Rule.** In `src/inspector/` and `src/debug/`, preserve three invariants around
side-effect checks and execution termination:

1. **Side-effect check mode is per-call and non-reentrant.**
   `Debug::StartSideEffectCheckMode()` covers only the wrapped user-code call
   (`DebugEvaluate::Global`, `DebugEvaluate::Evaluate`,
   `v8::debug::CallFunctionOn`). Wrap post-processing that touches JS objects or
   getters when `throwOnSideEffect` is enabled (such as wrapping results or
   exceptions, building previews, or reading `.repl_result`) in
   `v8::debug::SideEffectCheckScope`. Never nest `StartSideEffectCheckMode()` or
   `SideEffectCheckScope` when side-effect check mode is already active (guard
   with `SideEffectCheckScope::IsActive(isolate)` if reachable in both states).
2. **Propagate execution termination instead of swallowing or clearing it.**
   `v8::TryCatch::HasCaught()` returns `true` on execution termination (with
   `Exception()` returning `null`), and subsequent V8 API calls entering
   `PrepareForExecutionScope` clear the isolate's internal exception. Check
   `tryCatch.HasTerminated() || !tryCatch.CanContinue()` before `HasCaught()`,
   do not `Reset()` or `continue` past a terminated `TryCatch`, and stop calling
   V8 APIs once `isolate->IsExecutionTerminating()` is true (unless explicitly
   calling `CancelTerminateExecution()`).
3. **Do not run microtasks or resolve thenables under `throwOnSideEffect`.**
   Use `v8::MicrotasksScope::kDoNotRunMicrotasks`, and do not create a
   `v8::Promise::Resolver` or attach `ProtocolPromiseHandler` callbacks. With
   `awaitPromise` or `replMode`, unwrap only an already fulfilled `v8::Promise`
   and call `v8::debug::ThrowSideEffectError()` otherwise.

Do not flag paths that return immediately on termination or that run after an
explicit `CancelTerminateExecution()`.

**Why.** Leaving post-processing outside `SideEffectCheckScope` lets
`throwOnSideEffect` commands run observable getters or traps during wrapping,
while nesting it trips the `DebugInfo::kBreakpoints` invariant. Continuing into
another V8 API call or resetting `v8::TryCatch` after termination clears the
pending termination exception and lets user JS keep executing.
Running microtasks or resolving a thenable runs user JS outside the
side-effect check.

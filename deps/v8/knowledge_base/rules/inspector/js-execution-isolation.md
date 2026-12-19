---
name: v8/inspector-js-execution-isolation
description: Keep code reachable from API interrupts free of JS, and never run page JS while passively inspecting values.
rubric: security
severity: blocking
citations:
  - path: include/v8-isolate.h
    quote: >-
      Registered |callback| must not reenter interrupted Isolate.
  - path: src/execution/stack-guard.h
    quote: >-
      V(API_INTERRUPT, ApiInterrupt, 4, InterruptLevel::kNoHeapWrites)
---

**Rule.** In `src/inspector/` and `src/debug/`, do not run page JS from passive
inspection (previews, descriptions, internal objects) or from code that can run
inside an `Isolate::RequestInterrupt` callback, such as CDP dispatch:

1. Never open `v8::Isolate::AllowJavascriptExecutionScope` on paths reachable
   from an interrupt, such as `dispatchProtocolMessage()`, `V8Regex`, or
   internal script compilation. Only `V8Debugger::handleProgramBreak()` (once
   paused) and `Debug::ProcessCompileEvent()` (after deoptimizing the topmost
   frame) re-allow JS.
2. Check `v8::debug::IsJavascriptExecutionAllowed()` before calling embedder
   hooks that may run JS, such as `ensureDefaultContextInGroup()`. Use the
   JS-free helpers `v8::debug::CreateBareContext()` and
   `v8::debug::ExecRegExp()` for internal contexts and regexps.
3. Decide whether calling a getter or function is safe with the allowlist
   `v8::debug::IsBuiltinOrApiFunction()`, never with
   `ScriptId() == v8::UnboundScript::kNoScriptId`, which also holds for bound
   functions and callable proxies that run page JS.
4. Populate inspector-owned objects with `createDataProperty()`, not
   `v8::Object::Set()`, which can run prototype setters.

Do not flag code that runs JS on explicit request (`Runtime.evaluate`,
`Runtime.callFunctionOn`, a getter the user clicked) unless it re-allows JS, or
`Set()` on null-prototype objects.

**Why.** API interrupts run at stack checks where the interrupted optimized
code assumes no heap writes. Page JS reached through getters, proxy traps,
`Object.prototype` setters, or `Error.prepareStackTrace` has caused JIT memory
corruption there, and DevTools must not run page JS just to display a value.

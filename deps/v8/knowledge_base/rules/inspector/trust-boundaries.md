---
name: v8/inspector-trust-boundaries
description: Gate isolate-wide CDP features on kFullyTrusted, scope every lookup to the session's contextGroupId, and keep raw pointers and privileged helpers away from in-sandbox memory and page JS.
rubric: security
severity: blocking
citations:
  - path: src/inspector/SECURITY.md
    quote: >-
      untrusted CDP clients (`V8Inspector::kUntrusted`, such as
      `chrome.debugger` extensions) must not be able to execute JavaScript in,
      mutate state of, or inspect runtime variable values from execution
      contexts belonging to another `contextGroupId`
  - path: src/inspector/v8-console.cc
    quote: >-
      "get"-ting these functions from the global proxy is considered a side-effect.
---

**Rule.** In `src/inspector/`, treat CDP clients, page JS, and in-sandbox
memory as untrusted:

1. Reject `V8Inspector::kUntrusted` sessions for isolate-wide features, such as
   the `Profiler` and `HeapProfiler` domains, `Runtime.getHeapUsage`, or
   `Runtime.terminateExecution`. Untrusted sessions have no profiler agents, so
   null-check `profilerAgent()` and `heapProfilerAgent()`.
2. Resolve contexts, objects, scripts, and call frames within the session's
   `contextGroupId`, checking every part of a composite ID: a call-frame ID
   must resolve to a frame in the session's group. Never use
   `v8::Context::GetSecurityToken()` as an access check or treat group `0` as a
   wildcard.
3. Never store raw C++ pointers in in-sandbox objects such as `v8::Map` or
   `ArrayBuffer`. Use range-checked indices, or `v8::CppHeapExternal` and
   `v8::Object::Wrap` with a dedicated `CppHeapPointerTag`; callbacks that
   `Unwrap` their receiver need a `v8::Signature` and a null check.
4. Install getters for privileged CommandLineAPI helpers, such as `debug`,
   `inspect`, and `queryObjects`, with `v8::SideEffectType::kHasSideEffect`.
5. Wrap `Runtime.exceptionThrown` exceptions into `RemoteObject`s only if their
   script origin `IsSharedCrossOrigin()`.

Do not flag stack trace locations from other context groups, which
`SECURITY.md` allows.

**Why.** Missing checks let a `chrome.debugger` extension run JS in, read, or
terminate other pages in the same isolate, let sandbox corruption forge
out-of-sandbox pointers, or hand privileged helpers and opaque cross-origin
errors to page JS.

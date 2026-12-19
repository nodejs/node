---
name: v8/inspector-lifetime-and-reentrancy
description: Keep inspector sessions, agents, contexts, and injected scripts alive, or look them up again, across calls that can run JS, pause, or call the embedder.
rubric: security
severity: blocking
citations:
  - path: src/inspector/v8-inspector-impl.cc
    quote: >-
      Retrieve by ids each time since |callback| may destroy some contexts.
  - path: src/inspector/injected-script.cc
    quote: >-
      Re-initialize after returning from JS.
---

**Rule.** In `src/inspector/`, a call that can run JS (getters, custom
formatters, `Error.prepareStackTrace`), enter the pause loop, or call the
`V8InspectorClient` or channel can destroy the current `V8InspectorSessionImpl`,
its agents, an `InspectedContext`, or an `InjectedScript`. Across such calls:

1. Hold `V8InspectorSessionImpl::KeepSessionAliveScope` and `std::shared_ptr`s
   to the context and injected script, or look them up again by ID
   (`sessionById()`, `getContext()`) before using them or `this`.
2. Iterate over a snapshot of session, context, script, or message IDs and look
   up each entry again, as `forEachSession()` does. Recognize a recreated
   `V8ConsoleMessageStorage` by its `id()`, not by its address.
3. After JS ran, call `InjectedScript::Scope::initialize()` again and check
   the result before using `injectedScript()` or `context()`.
4. Interrupt callbacks, posted tasks, and promise reactions can run after
   teardown. Get the inspector from `v8::debug::GetInspector(isolate)` and
   check it for null, or lock a `std::weak_ptr` token before using a raw
   pointer.
5. Update state and move owned callbacks out of members before calling
   `sendSuccess()`, `sendFailure()`, or the channel.

Do not flag code that cannot run JS, pause, or reach the embedder, such as plain
lookups or teardown that only clears containers.

**Why.** Re-entrant JS, nested pauses, and synchronous session teardown have
freed these objects in the middle of inspector calls, causing heap
use-after-free in the renderer.

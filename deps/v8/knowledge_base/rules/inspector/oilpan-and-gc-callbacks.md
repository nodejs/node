---
name: v8/inspector-oilpan-and-gc-callbacks
description: Hold Oilpan objects through cppgc handles, avoid swept objects and a destroyed inspector in destructors and callbacks, and keep JS and CDP work out of GC weak callbacks.
rubric: security
severity: blocking
citations:
  - path: src/inspector/inspected-context.cc
    quote: >-
      ContextCollected callbacks may invoke JS which cannot run from inside the GC.
  - path: src/inspector/v8-console.h
    quote: |-
      // Dereferencing m_console during sweeping is prohibited by Oilpan rules
        // since V8Console is an on-heap object that might have already been swept.
---

**Rule.** In `src/inspector/`, objects such as `V8Console`, `TaskInfo`,
`ManagedChannel`, and `v8::MicrotaskQueue` live on the Oilpan (cppgc) heap, and
Blink's GC plugin does not check the `v8_inspector` namespace:

1. Fields of off-heap classes that point to Oilpan objects must be
   `cppgc::Persistent` or `cppgc::WeakPersistent` (null-check `Get()`), not raw
   pointers, unless the class is marked `CPPGC_STACK_ALLOCATED()`.
2. Do not dereference `cppgc::Member` fields or other Oilpan objects in an
   Oilpan destructor, since they may already be swept. Keep an off-heap handle
   such as `v8::Isolate*` and look up live state with
   `v8::debug::GetInspector()`.
3. Oilpan objects can outlive `V8InspectorImpl`. Entry points such as the
   `V8Console::call()` wrappers and `TaskInfo::runTask()` must return early, not
   `CHECK`, when `clearInspector()` has cleared `m_inspector`.
4. GC weak callbacks must not run JS, enter a context, allocate on the V8 heap,
   or send CDP messages. Reset the handle and post the remaining work to
   `GetForegroundTaskRunner()`.

Do not flag raw pointers to objects that are not on the Oilpan heap.

**Why.** Oilpan does not trace raw pointers from outside its heap and sweeps in
no fixed order, so these mistakes become use-after-free. Sending a CDP response
from a weak callback during the GC pause has also caused a renderer
use-after-free.

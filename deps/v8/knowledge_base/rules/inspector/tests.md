---
name: v8/inspector-tests
description: Flag inspector test traps that let a test pass without exercising the change, or hang or flake on stress variants.
rubric: testing
severity: should_fix
citations:
  - path: test/inspector/task-runner.cc
    quote: >-
      if (!i::v8_flags.stress_incremental_marking) {
  - path: src/interpreter/bytecode-generator.cc
    quote: >-
      Unused variables don't need to be visited.
---

**Rule.** When reviewing added or modified tests in `test/inspector/`, flag
these inspector-specific traps when they are visible in the diff:

1. `Debugger.setBreakpointByUrl` succeeds with `locations: []` when nothing
   resolves. Check that `-expected.txt` shows the behavior under test, such as
   non-empty `locations`, an actual pause, or a value instead of an error.
2. The bytecode generator skips function declarations that are never used, so
   breakpoints in an unreferenced nested function never resolve. Reference or
   call the function, for example `return inner;`.
3. `inspector-test` does not run posted platform tasks under
   `--stress-incremental-marking`, and `HeapProfiler.takeHeapSnapshot` posts a
   task when not paused. Tests that rely on posted tasks need
   `// Flags: --no-stress-incremental-marking`.
4. `Runtime.evaluate` with `awaitPromise` does not pump background work such as
   `WebAssembly.compile()`. Start the work without `awaitPromise` and call
   `await InspectorTest.waitForPendingTasks()`.

Do not flag tests that intentionally expect empty `locations` or an error.

**Why.** These traps let inspector tests pass without covering the change, or
hang and time out on stress variants.

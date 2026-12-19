---
name: v8/debug-state-and-snapshots
description: Keep side-effect-check, breakpoint, and restart-frame state in src/debug consistent, and keep debugger activation out of startup snapshot creation.
rubric: correctness
severity: should_fix
citations:
  - path: src/debug/debug.h
    quote: |-
      // For code that runs JS or unwinds frames. False while a DebugScope is
        // active, so embedder JS that runs from inspector notifications does not see
        // the pending restart.
  - path: src/debug/debug-interface.cc
    quote: >-
      Cannot set debug delegate while creating a snapshot
---

**Rule.** In `src/debug/`, preserve these invariants of the debugger state:

1. While `isolate->debug_execution_mode()` is `DebugInfo::kSideEffects`,
   breakpoint code (`ApplyBreakPoints()`, `ClearBreakPoints()`) must not patch
   bytecode or switch a `DebugInfo` back to `kBreakpoints`.
2. Inside a `DebugScope`, check `has_scheduled_restart_frame()` right after a
   delegate callback such as `OnInstrumentationBreak()`. Code that runs JS or
   unwinds frames must use `IsRestartFrameScheduled()`.
3. Keep rejecting `SetContextId()` and `SetDebugDelegate()` while
   `isolate->serializer_enabled()`, and keep the passive `SetInspector()`
   allowed for snapshot generators such as Blink's.

Do not flag code that only reads this state.

**Why.** Relabeling a `DebugInfo` during a side-effect check left side-effect
`DebugBreak` bytecodes in place and led to type confusion, a dropped restart
crashed the deoptimizer, and global handles from an active debugger break
startup snapshot creation.

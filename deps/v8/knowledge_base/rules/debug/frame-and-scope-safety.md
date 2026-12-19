---
name: v8/debug-frame-and-scope-safety
description: Bounds-check frame and context slot indices, read context slots only when the context matches the scope, refuse debugger writes to synthetic or uninitialized variables, and restart only plain JS frames.
rubric: security
severity: blocking
citations:
  - path: src/debug/debug-scopes.cc
    quote: |-
      // Context::get() only DCHECKs the index. Make sure a context that is
              // out of sync with the parsed scope can't cause an out-of-bounds read.
  - path: src/debug/debug-scopes.cc
    quote: |-
      // Synthetic variables are compiler-introduced and not exposed to the user, so
        // they may carry values outside the JSAny type and must not be overwritten.
---

**Rule.** In `src/debug/`, scope metadata can disagree with the actual frame and
context (stale scopes, in-sandbox corruption), so treat it as untrusted:

1. Before reading or writing a frame or context slot, bound the index with
   `SBXCHECK` (native stack slots) or `CHECK` (heap slots), using bounds such
   as `BytecodeArray::register_count()`, `ComputeExpressionsCount()`, or
   `Context::length()`.
2. Read context-allocated variables, including `this`, only after
   `HasContext()` succeeds and `ContextSlotIndex()` matches the expected slot;
   otherwise report the variable as unavailable.
3. Debugger writes through `ScopeIterator::SetVariableValue()`, which
   `DebugEvaluate` also uses, must skip synthetic variables
   (`ScopeInfo::VariableIsSynthetic()`) and TDZ holes (`IsTheHole()`,
   `IsTdzHole()`, `IsElementTdzHole()`). After writing a `kNotAssigned` context
   slot, call `MarkContextSlotNotAssignedIsUnreliable()`.
4. Restart only plain JS frames: `DebugStackTraceIterator::CanBeRestarted()`
   and the `CHECK`s in `Debug::PrepareRestartFrame()` must reject non-JS,
   constructor, and class-constructor frames.

Do not flag `DCHECK`s on indices that a dominating `SBXCHECK` or `CHECK` already
bounds, and do not ask for `SBXCHECK`s on values that never index frame or
context memory.

**Why.** Unchecked indices have written outside the native stack frame, a
context out of sync with its scope let a page choose `this` through an
out-of-bounds read, and restarting a derived constructor caused type confusion.

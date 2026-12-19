---
name: v8/test-rigor
description: Flag V8-specific mjsunit test flaws such as organic warmup loops, redundant Maglev flags or duplicates, and dead-path traps.
rubric: testing
severity: should_fix
---

**Rule.** When reviewing added or modified `test/mjsunit/` tests, flag these
V8-specific flaws when directly visible in the diff:

- **Organic warmup or busy-wait loops.** Replace large iteration loops used only
  to trigger feedback allocation, optimization, OSR, interrupts, or GC with
  deterministic intrinsics (`%PrepareFunctionForOptimization`,
  `%OptimizeFunctionOnNextCall`, `%OptimizeOsr`, `%ExhaustInterruptBudget`,
  `gc()`). When recommending `%PrepareFunctionForOptimization` before
  `%OptimizeFunctionOnNextCall`, suggest at least two warmup calls so feedback
  slots that require a pre-initialization step (such as object/array literal
  boilerplates) are populated before optimization. Do not flag tests that
  deliberately avoid `--allow-natives-syntax` or that test tier-up or budget
  heuristics directly.
- **Maglev duplication and variant flags.** In `%OptimizeFunctionOnNextCall`
  regression tests, omit `--optimize-on-next-call-optimizes-to-maglev` (and
  unnecessary `--no-turbofan`) and do not duplicate a test solely for Maglev;
  testrunner variants already run those tests under Maglev. Exempt tests that
  explicitly assert Maglev-specific behavior (such as `isMaglevved`).
- **V8-specific dead-path traps.** Flag inputs that bypass the modified path due
  to V8 semantics, such as an earlier call on the same closure widening feedback
  (use a fresh closure), an uncalled lazy function staying as preparse data
  instead of bytecode, or a literal regex compiling to `ATOM` instead of
  Irregexp. Do not claim a test misses the target path without tracing the
  concrete reason in code.

**Why.** Organic warmup loops drift with tier-up budgets and time out on debug,
sanitizer, and simulator bots, while redundant variant flags shrink coverage and
V8 execution shortcuts let broken builds pass silently.

## Example (warmup loop)

Bad:

```js
for (let i = 0; i < 10000; i++) {
  foo(i);
}
foo(-0);
```

Good:

```js
// Flags: --allow-natives-syntax
%PrepareFunctionForOptimization(foo);
foo(1);
foo(2);
%OptimizeFunctionOnNextCall(foo);
foo(-0);
```

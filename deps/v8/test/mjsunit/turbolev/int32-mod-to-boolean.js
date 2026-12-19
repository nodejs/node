// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev
// Flags: --no-optimize-on-next-call-optimizes-to-maglev

// MaglevGraphBuilder emits a truncating Int32Modulus when an int32 modulus is
// directly followed by a boolean consumer or a dead accumulator, avoiding eager
// deopts on zero or -1 divisors and -0 remainders. Exact numeric results must
// be preserved whenever the remainder can be observed in any other way.

function notMod(a, b) {
  return !(a % b);
}

function dblNotMod(a, b) {
  return !!(a % b);
}

function boolMod(a, b) {
  return Boolean(a % b);
}

function branchMod(a, b) {
  if (a % b) return 1;
  return 2;
}

function branchNotMod(a, b) {
  if (!(a % b)) return 1;
  return 2;
}

function ternaryMod(a, b) {
  return (a % b) ? 1 : 2;
}

const kInt32Min = -0x80000000;
const kInt32Max = 0x7fffffff;
const kSmiMin = -0x40000000;
const kSmiMax = 0x3fffffff;

for (const fn of [
       notMod, dblNotMod, boolMod, branchMod, branchNotMod, ternaryMod]) {
  %PrepareFunctionForOptimization(fn);
}
for (let i = 0; i < 4; i++) {
  assertEquals(false, notMod(7, 3));
  assertEquals(true, notMod(6, 3));
  assertEquals(true, dblNotMod(7, 3));
  assertEquals(false, dblNotMod(6, 3));
  assertEquals(true, boolMod(7, 3));
  assertEquals(false, boolMod(6, 3));
  assertEquals(1, branchMod(7, 3));
  assertEquals(2, branchMod(6, 3));
  assertEquals(2, branchNotMod(7, 3));
  assertEquals(1, branchNotMod(6, 3));
  assertEquals(1, ternaryMod(7, 3));
  assertEquals(2, ternaryMod(6, 3));
}
for (const fn of [
       notMod, dblNotMod, boolMod, branchMod, branchNotMod, ternaryMod]) {
  %OptimizeFunctionOnNextCall(fn);
}

const cases = [
  // Non-negative dividend and positive divisor.
  [0, 1, false],
  [0, 5, false],
  [6, 3, false],
  [7, 3, true],
  [kSmiMax, kSmiMax, false],
  [kSmiMax, kSmiMax - 1, true],
  [1, kSmiMax, true],

  // Division by zero yields falsy NaN without deopting.
  [0, 0, false],
  [5, 0, false],
  [-5, 0, false],
  [kSmiMin, 0, false],

  // Divisor -1 yields falsy zero without trapping or deopting.
  [0, -1, false],
  [5, -1, false],
  [-5, -1, false],
  [kSmiMin, -1, false],

  // Negative operands including -0 remainders must not deopt.
  [-4, 2, false],
  [-5, 2, true],
  [4, -2, false],
  [5, -3, true],
  [-5, -3, true],
  [-6, -3, false],
  [kSmiMin, 2, false],
  [kSmiMin, 3, true],
  [kSmiMin, -2, false],
  [kSmiMin, -3, true],
  [kSmiMax, kSmiMin, true],
];

for (const [a, b, truthy] of cases) {
  assertEquals(!truthy, notMod(a, b), `notMod(${a}, ${b})`);
  assertEquals(truthy, dblNotMod(a, b), `dblNotMod(${a}, ${b})`);
  assertEquals(truthy, boolMod(a, b), `boolMod(${a}, ${b})`);
  assertEquals(truthy ? 1 : 2, branchMod(a, b), `branchMod(${a}, ${b})`);
  assertEquals(truthy ? 2 : 1, branchNotMod(a, b), `branchNotMod(${a}, ${b})`);
  assertEquals(truthy ? 1 : 2, ternaryMod(a, b), `ternaryMod(${a}, ${b})`);
}

assertOptimized(notMod);
assertOptimized(dblNotMod);
assertOptimized(branchMod);
assertOptimized(branchNotMod);
assertOptimized(ternaryMod);

// ModSmi followed by JumpIfToBooleanTrue.
function branchNotModSmi(a) {
  if (!(a % 15)) return 1;
  return 2;
}
%PrepareFunctionForOptimization(branchNotModSmi);
assertEquals(1, branchNotModSmi(30));
assertEquals(2, branchNotModSmi(31));
%OptimizeFunctionOnNextCall(branchNotModSmi);
assertEquals(1, branchNotModSmi(0));
assertEquals(1, branchNotModSmi(-15));
assertEquals(2, branchNotModSmi(-14));
assertEquals(2, branchNotModSmi(kSmiMin));
assertOptimized(branchNotModSmi);

// Truncating modulus inside an inlined callee stays optimized too.
function notModHelper(a, b) {
  return !(a % b);
}
function inlinedNotMod(a, b) {
  return notModHelper(a, b);
}
%PrepareFunctionForOptimization(notModHelper);
%PrepareFunctionForOptimization(inlinedNotMod);
assertEquals(false, inlinedNotMod(7, 3));
assertEquals(true, inlinedNotMod(6, 3));
%OptimizeFunctionOnNextCall(inlinedNotMod);
assertEquals(true, inlinedNotMod(5, 0));
assertEquals(true, inlinedNotMod(-4, 2));
assertEquals(true, inlinedNotMod(kSmiMin, -1));
assertEquals(false, inlinedNotMod(-5, 2));
assertOptimized(inlinedNotMod);

// Inlined constant-0 divisor exercises the zero-divisor range branch in
// TruncatingMod and constant short-circuiting in lowering.
function notModHelperZero(a, b, run) {
  if (run) return !(a % b);
  return true;
}
function inlinedNotModZero(a, run) {
  return notModHelperZero(a, 0, run);
}
%PrepareFunctionForOptimization(notModHelperZero);
%PrepareFunctionForOptimization(inlinedNotModZero);
assertEquals(false, notModHelperZero(7, 3, true));
assertEquals(true, notModHelperZero(6, 3, true));
assertEquals(true, inlinedNotModZero(7, false));
assertEquals(true, inlinedNotModZero(6, false));
%OptimizeFunctionOnNextCall(inlinedNotModZero);
assertEquals(true, inlinedNotModZero(5, true));
assertEquals(true, inlinedNotModZero(0, true));
assertEquals(true, inlinedNotModZero(-5, true));
assertEquals(true, inlinedNotModZero(kSmiMin, true));
assertOptimized(inlinedNotModZero);

// Full int32 boundaries via Int32Array including kInt32Min % -1.
const i32 = new Int32Array([
  kInt32Min, kInt32Max, 0, -1, 2, 3, -2, -3, kInt32Max - 1,
]);
function int32NotMod(idxA, idxB) {
  return !(i32[idxA] % i32[idxB]);
}
function int32BranchMod(idxA, idxB) {
  if (i32[idxA] % i32[idxB]) return 1;
  return 2;
}
%PrepareFunctionForOptimization(int32NotMod);
%PrepareFunctionForOptimization(int32BranchMod);
for (let i = 0; i < 4; i++) {
  assertEquals(true, int32NotMod(4, 4));
  assertEquals(false, int32NotMod(5, 4));
  assertEquals(2, int32BranchMod(4, 4));
  assertEquals(1, int32BranchMod(5, 4));
}
%OptimizeFunctionOnNextCall(int32NotMod);
%OptimizeFunctionOnNextCall(int32BranchMod);

const int32Cases = [
  [0, 2, false],
  [0, 3, false],
  [0, 4, false],
  [0, 5, true],
  [0, 6, false],
  [0, 7, true],
  [1, 2, false],
  [1, 3, false],
  [1, 1, false],
  [1, 8, true],
  [1, 0, true],
  [0, 0, false],
  [0, 1, true],
  [2, 0, false],
  [2, 3, false],
  [3, 0, true],
];
for (const [ia, ib, truthy] of int32Cases) {
  assertEquals(
      !truthy, int32NotMod(ia, ib), `int32NotMod(${i32[ia]}, ${i32[ib]})`);
  assertEquals(
      truthy ? 1 : 2, int32BranchMod(ia, ib),
      `int32BranchMod(${i32[ia]}, ${i32[ib]})`);
}
assertOptimized(int32NotMod);
assertOptimized(int32BranchMod);

// Constant -1 divisor exercises constant folding with Int32 inputs.
function modByConstNegOne(idx) {
  if (i32[idx] % -1) return 1;
  return 2;
}
%PrepareFunctionForOptimization(modByConstNegOne);
assertEquals(2, modByConstNegOne(4));
assertEquals(2, modByConstNegOne(5));
%OptimizeFunctionOnNextCall(modByConstNegOne);
assertEquals(2, modByConstNegOne(0));
assertEquals(2, modByConstNegOne(1));
assertOptimized(modByConstNegOne);

// Runtime-variable power-of-two divisors use the bitmask fast path without
// deopting on zero or negative inputs.
function dynPow2ModBranch(a, cap) {
  if (a % cap) return 1;
  return 2;
}
%PrepareFunctionForOptimization(dynPow2ModBranch);
dynPow2ModBranch(7, 4);
dynPow2ModBranch(8, 4);
%OptimizeFunctionOnNextCall(dynPow2ModBranch);
for (const cap of [1, 2, 4, 8, 16, 1024, 1 << 27]) {
  assertEquals(2, dynPow2ModBranch(0, cap));
  assertEquals(2, dynPow2ModBranch(cap, cap));
  assertEquals(2, dynPow2ModBranch(cap * 3, cap));
  assertEquals(cap === 1 ? 2 : 1, dynPow2ModBranch(cap + 1, cap));
  assertEquals(2, dynPow2ModBranch(-cap, cap));
  assertEquals(cap === 1 ? 2 : 1, dynPow2ModBranch(-cap - 1, cap));
  assertEquals(2, dynPow2ModBranch(cap, -cap));
}
assertEquals(2, dynPow2ModBranch(7, 0));
assertEquals(2, dynPow2ModBranch(kSmiMin, -1));
assertOptimized(dynPow2ModBranch);

// A constant power-of-two divisor with a non-negative dividend still reduces
// to a bitmask once the modulus is truncating.
function constPow2ModBranch(a) {
  if ((a & 0xffff) % 16) return 1;
  return 2;
}
%PrepareFunctionForOptimization(constPow2ModBranch);
assertEquals(2, constPow2ModBranch(32));
assertEquals(1, constPow2ModBranch(33));
%OptimizeFunctionOnNextCall(constPow2ModBranch);
assertEquals(2, constPow2ModBranch(0));
assertEquals(2, constPow2ModBranch(32));
assertEquals(1, constPow2ModBranch(33));
assertEquals(2, constPow2ModBranch(-16));
assertEquals(1, constPow2ModBranch(-1));
assertEquals(2, constPow2ModBranch(kSmiMin));
assertOptimized(constPow2ModBranch);

// Register-stored remainders stay on the deopting path for soundness and
// still produce the right boolean results across blocks.
function multiBoolMod(a, b, c) {
  const r = a % b;
  let result = r ? 1 : 2;
  if (c) {
    if (!r) result += 10;
  }
  return result;
}
%PrepareFunctionForOptimization(multiBoolMod);
for (let i = 0; i < 4; i++) {
  assertEquals(1, multiBoolMod(7, 3, i % 2 == 0));
  assertEquals(i % 2 == 0 ? 12 : 2, multiBoolMod(6, 3, i % 2 == 0));
}
%OptimizeFunctionOnNextCall(multiBoolMod);
assertEquals(1, multiBoolMod(7, 3, true));
assertEquals(12, multiBoolMod(5, 0, true));
assertEquals(2, multiBoolMod(5, 0, false));
assertEquals(12, multiBoolMod(-4, 2, true));
assertEquals(12, multiBoolMod(kSmiMin, -1, true));
assertEquals(1, multiBoolMod(-5, 2, true));

// Merge points right before ToBooleanLogicalNot or JumpIfToBoolean must stay
// on the deopting path.
function mergeBeforeNot(a, b, c) {
  return !(c ? 1 : (a % b));
}
function mergeBeforeBranch(a, b, c) {
  if (c ? 1 : (a % b)) return 1;
  return 2;
}
for (const fn of [mergeBeforeNot, mergeBeforeBranch]) {
  %PrepareFunctionForOptimization(fn);
}
for (let i = 0; i < 4; i++) {
  assertEquals(false, mergeBeforeNot(7, 3, false));
  assertEquals(false, mergeBeforeNot(6, 3, true));
  assertEquals(1, mergeBeforeBranch(7, 3, false));
  assertEquals(1, mergeBeforeBranch(6, 3, true));
}
for (const fn of [mergeBeforeNot, mergeBeforeBranch]) {
  %OptimizeFunctionOnNextCall(fn);
}
assertEquals(true, mergeBeforeNot(5, 0, false));
assertEquals(true, mergeBeforeNot(-4, 2, false));
assertEquals(false, mergeBeforeNot(5, 0, true));
assertEquals(2, mergeBeforeBranch(5, 0, false));
assertEquals(2, mergeBeforeBranch(-4, 2, false));
assertEquals(1, mergeBeforeBranch(5, 0, true));

// The remainder is consumed by a branch inside of a loop. Warm up with
// non-negative dividends only, since a -0 remainder would generalize the
// feedback to doubles.
function countNonMultiples(from, to, d) {
  let count = 0;
  for (let i = from; i < to; i++) {
    if (i % d) count++;
  }
  return count;
}
%PrepareFunctionForOptimization(countNonMultiples);
assertEquals(6, countNonMultiples(0, 9, 3));
assertEquals(6, countNonMultiples(0, 9, 3));
%OptimizeFunctionOnNextCall(countNonMultiples);
assertEquals(6, countNonMultiples(0, 9, 3));
assertEquals(12, countNonMultiples(-9, 9, 3));
assertEquals(12, countNonMultiples(-9, 9, -3));
assertEquals(0, countNonMultiples(-9, 9, 0));
assertEquals(0, countNonMultiples(-9, 9, -1));
assertEquals(0, countNonMultiples(-9, 9, 1));
assertEquals(17, countNonMultiples(-9, 9, kSmiMin));
assertOptimized(countNonMultiples);

// An unused remainder does not need to deopt either.
function unusedMod(a, b) {
  a % b;
  return a;
}
%PrepareFunctionForOptimization(unusedMod);
assertEquals(7, unusedMod(7, 3));
assertEquals(6, unusedMod(6, 3));
%OptimizeFunctionOnNextCall(unusedMod);
assertEquals(7, unusedMod(7, 3));
assertEquals(5, unusedMod(5, 0));
assertEquals(-4, unusedMod(-4, 2));
assertEquals(kSmiMin, unusedMod(kSmiMin, -1));
assertOptimized(unusedMod);

// Exact NaN and -0 results must be preserved whenever the remainder has a use
// that is not a boolean conversion, including uses in deopt frames. Each case
// gets a fresh function so that an earlier deopt cannot pollute its feedback.
let freshFunctionCount = 0;
function checkExact(body, args, expected) {
  const fn = new Function('a', 'b', 'c', `${body} // ${freshFunctionCount++}`);
  %PrepareFunctionForOptimization(fn);
  for (let i = 0; i < 4; i++) {
    fn(7, 3, false);
    fn(6, 3, false);
  }
  %OptimizeFunctionOnNextCall(fn);
  assertEquals(expected, fn(...args), `${body} with ${args}`);
}

const exactCases = [
  // A truncated NaN must not flow into an addition and turn into 1.
  ['return ((a % b) + 1) | 0;', [5, 0], 0],
  ['return ((a % b) + 1) | 0;', [-4, 2], 1],
  ['return ((a % b) + 1) | 0;', [kSmiMin, -1], 1],
  ['return ((a % b) + 1) | 0;', [7, 3], 2],
  ['return ((a % b) - 1) | 0;', [5, 0], 0],
  ['return (a % b) | 0;', [5, 0], 0],
  ['return (a % b) | 0;', [-4, 2], 0],

  // NaN is falsy but does not compare equal to zero.
  ['return a % b == 0;', [5, 0], false],
  ['return a % b == 0;', [-4, 2], true],
  ['return a % b === 0;', [5, 0], false],
  ['if (a % b == 0) return 1; return 2;', [5, 0], 2],
  ['return a % b != 0;', [5, 0], true],

  // The remainder itself escapes.
  ['return a % b;', [5, 0], NaN],
  ['return a % b;', [-4, 2], -0],
  ['return a % b;', [-4, -1], -0],
  ['return a % b;', [4, -1], 0],
  ['return a % b;', [kSmiMin, -1], -0],

  // The remainder has both a boolean use and another use.
  ['const r = a % b; return [!r, r];', [5, 0], [true, NaN]],
  ['const r = a % b; return [!r, r];', [-4, 2], [true, -0]],
  ['const r = a % b; if (r) return 1; return r;', [5, 0], NaN],
  ['const r = a % b; if (r) return 1; return r;', [-4, 2], -0],

  // The remainder flows into a phi before being converted to a boolean.
  ['let r = a % b; if (c) r = 7; return r;', [5, 0, false], NaN],
  ['let r = a % b; if (c) r = 7; return r;', [-4, 2, false], -0],
  ['let r = a % b; if (c) r = 7; return r ? 1 : 2;', [5, 0, false], 2],
  ['let r = a % b; if (c) r = 7; return r ? 1 : 2;', [5, 0, true], 1],

  // The remainder is live across a deopt point.
  [
    'const r = a % b; const t = Boolean(r); if (c) %DeoptimizeNow();' +
        'return [t, r];',
    [5, 0, true], [false, NaN]
  ],
  [
    'const r = a % b; const t = Boolean(r); if (c) %DeoptimizeNow();' +
        'return [t, r];',
    [-4, 2, true], [false, -0]
  ],
  [
    'const r = a % b; const t = Boolean(r); if (c) %DeoptimizeNow();' +
        'return [t, r];',
    [-4, -1, true], [false, -0]
  ],
  [
    'const r = a % b; const t = Boolean(r); if (c) %DeoptimizeNow();' +
        'return [t, r];',
    [-5, 2, true], [true, -1]
  ],

  // Folds that assume int32 representation rely on the zero-divisor deopt.
  ['const r = a % b; return r !== r;', [5, 0], true],
  ['const r = a % b; return r === r;', [5, 0], false],
  ['const r = a % b; return r <= r;', [5, 0], false],
  ['const r = a % b; return r >= r;', [5, 0], false],
  ['const r = a % b; return r == r;', [5, 0], false],
  ['const r = a % b; return r != r;', [5, 0], true],
  ['return Number.isNaN(a % b);', [5, 0], true],
  ['return Number.isFinite(a % b);', [5, 0], false],
  ['return Number.isInteger(a % b);', [5, 0], false],
  ['return isNaN(a % b);', [5, 0], true],
  ['return isFinite(a % b);', [5, 0], false],
  ['return Object.is(a % b, -0);', [-4, 2], true],
  ['return Object.is(a % b, -0);', [4, 2], false],
  [
    'const r = a % b; if (r !== r) return "nan"; return r ? 1 : 2;',
    [5, 0], 'nan'
  ],
  [
    'const r = a % b; if (Number.isNaN(r)) return "nan"; return r ? 1 : 2;',
    [5, 0], 'nan'
  ],

  // Short-circuit && and || keep the accumulator live across JumpIfToBoolean.
  ['return (a % b) && 7;', [5, 0], NaN],
  ['return (a % b) && 7;', [-4, 2], -0],
  ['return (a % b) && 7;', [7, 3], 7],
  ['return (a % b) || 7;', [5, 0], 7],
  ['return (a % b) || 7;', [-4, 2], 7],
  ['return (a % b) || 7;', [7, 3], 1],

  // Switch compares with ===, so NaN must hit default rather than case 0.
  [
    'switch (a % b) { case 0: return "zero"; default: return "other"; }',
    [5, 0], 'other'
  ],
  [
    'switch (a % b) { case 0: return "zero"; default: return "other"; }',
    [-4, 2], 'zero'
  ],
  [
    'switch (a % b) { case 0: return "zero"; default: return "other"; }',
    [7, 3], 'other'
  ],

  // Exception-phi uses must preserve NaN and -0 when entering catch.
  [
    'let r = 1; try { r = a % b; if (c) throw 0; } catch (e) { return r; }' +
        'return r;',
    [5, 0, true], NaN
  ],
  [
    'let r = 1; try { r = a % b; if (c) throw 0; } catch (e) { return r; }' +
        'return r;',
    [-4, 2, true], -0
  ],
  [
    'try { if (a % b) throw 1; } catch (e) { return e; } return 0;',
    [5, 0], 0
  ],
  [
    'try { if (a % b) throw 1; } catch (e) { return e; } return 0;',
    [7, 3], 1
  ],
];
for (const [body, args, expected] of exactCases) {
  checkExact(body, args, expected);
}

// Inlined callee returning raw remainder must not drop deopts when the caller
// checks predicates or deopts with the remainder live in an inlined frame.
function rawMod(a, b) {
  return a % b;
}
function inlinedPredCaller(a, b) {
  const r = rawMod(a, b);
  if (r !== r) return 'nan';
  return r ? 1 : 2;
}
function inlinedDeoptNanCallee(a, b, c) {
  const r = a % b;
  const t = Boolean(r);
  if (c) %DeoptimizeNow();
  return [t, r];
}
function inlinedDeoptNanCaller(a, b, c) {
  return inlinedDeoptNanCallee(a, b, c);
}
function inlinedDeoptMinusZeroCallee(a, b, c) {
  const r = a % b;
  const t = Boolean(r);
  if (c) %DeoptimizeNow();
  return [t, r];
}
function inlinedDeoptMinusZeroCaller(a, b, c) {
  return inlinedDeoptMinusZeroCallee(a, b, c);
}
for (const fn of [
       rawMod, inlinedPredCaller, inlinedDeoptNanCallee, inlinedDeoptNanCaller,
       inlinedDeoptMinusZeroCallee, inlinedDeoptMinusZeroCaller]) {
  %PrepareFunctionForOptimization(fn);
}
for (let i = 0; i < 4; i++) {
  assertEquals(1, inlinedPredCaller(7, 3));
  assertEquals(2, inlinedPredCaller(6, 3));
  assertEquals([true, 1], inlinedDeoptNanCaller(7, 3, false));
  assertEquals([false, 0], inlinedDeoptNanCaller(6, 3, false));
  assertEquals([true, 1], inlinedDeoptMinusZeroCaller(7, 3, false));
  assertEquals([false, 0], inlinedDeoptMinusZeroCaller(6, 3, false));
}
%OptimizeFunctionOnNextCall(inlinedPredCaller);
assertEquals('nan', inlinedPredCaller(5, 0));
%OptimizeFunctionOnNextCall(inlinedDeoptNanCaller);
assertEquals([false, NaN], inlinedDeoptNanCaller(5, 0, true));
%OptimizeFunctionOnNextCall(inlinedDeoptMinusZeroCaller);
assertEquals([false, -0], inlinedDeoptMinusZeroCaller(-4, 2, true));

// Inputs that are not int32 deopt but still give the right boolean.
assertEquals(true, notMod(-0, 3));
assertEquals(true, boolMod(5.5, 2));
assertEquals(2, branchMod(NaN, 2));
assertEquals(1, branchMod(4, Infinity));
assertEquals(2, branchMod(0, Infinity));

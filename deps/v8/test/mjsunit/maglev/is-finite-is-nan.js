// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

function checkNumberIsFiniteTagged(x) {
  return Number.isFinite(x);
}

function checkNumberIsNaNTagged(x) {
  return Number.isNaN(x);
}

function checkNumberIsFiniteFloat64(a, b) {
  return Number.isFinite(a + b);
}

function checkNumberIsNaNFloat64(a, b) {
  return Number.isNaN(a + b);
}

function checkGlobalIsFiniteFloat64(a, b) {
  return isFinite(a + b);
}

function checkGlobalIsNaNFloat64(a, b) {
  return isNaN(a + b);
}

function checkNegatedValues(a, b) {
  const x = a + b;
  return [!Number.isFinite(x), !Number.isNaN(x), !isFinite(x), !isNaN(x)];
}

function checkBranchesFloat64(a, b) {
  const x = a + b;
  let mask = 0;
  if (Number.isFinite(x)) mask |= 1;
  if (!Number.isFinite(x)) mask |= 2;
  if (Number.isFinite(x) === false) mask |= 4;
  if (Number.isNaN(x)) mask |= 8;
  if (!Number.isNaN(x)) mask |= 16;
  if (Number.isNaN(x) === false) mask |= 32;
  if (isFinite(x)) mask |= 64;
  if (!isFinite(x)) mask |= 128;
  if (isFinite(x) === false) mask |= 256;
  if (isNaN(x)) mask |= 512;
  if (!isNaN(x)) mask |= 1024;
  if (isNaN(x) === false) mask |= 2048;
  return mask;
}

function checkInt32(x) {
  const v = x | 0;
  return [Number.isFinite(v), Number.isNaN(v), isFinite(v), isNaN(v)];
}

function checkUint32(x) {
  const v = x >>> 0;
  return [Number.isFinite(v), Number.isNaN(v), isFinite(v), isNaN(v)];
}

function checkIntPtr(ta) {
  const v = ta.length;
  return [Number.isFinite(v), Number.isNaN(v), isFinite(v), isNaN(v)];
}

function checkHoleyDouble(arr, i) {
  const v = arr[i];
  return [
    Number.isFinite(v),
    Number.isNaN(v),
    isFinite(v),
    isNaN(v),
    v,
  ];
}

function checkUndefinedDoublePhi(flag, a, b) {
  // Produces a HoleyFloat64 Phi holding undefined_nan when flag is true.
  const v = flag ? undefined : a + b;
  return [Number.isFinite(v), Number.isNaN(v), isFinite(v), isNaN(v)];
}

function checkSpecialNanBits(dv, flag) {
  // Load raw NaN bit patterns equal to kHoleNanInt64 / kUndefinedNanInt64;
  // direct Float64 and HoleyFloat64 Phi (after NaN silencing) must treat them
  // as real NaNs, unlike an actual undefined arm.
  const raw = dv.getFloat64(0, true);
  const maybeUndef = flag ? undefined : raw;
  return [
    Number.isFinite(raw),
    Number.isNaN(raw),
    isFinite(raw),
    isNaN(raw),
    Number.isFinite(maybeUndef),
    Number.isNaN(maybeUndef),
    isFinite(maybeUndef),
    isNaN(maybeUndef),
  ];
}

function checkNumberOrOddballAlt(x) {
  // Oddballs coerced via +0.5 or |0 must not leak into Number-only paths.
  return [
    x + 0.5,
    x | 0,
    Number.isFinite(x),
    Number.isNaN(x),
  ];
}

function checkKnownSmi(arr, i) {
  const v = arr[i];
  return [Number.isFinite(v), Number.isNaN(v), isFinite(v), isNaN(v)];
}

function checkNonNumber(obj) {
  const o = { a: obj };
  return [Number.isFinite(o), Number.isNaN(o)];
}

function checkNonNumberGlobal(x) {
  // Statically known String/JSReceiver should stay a builtin call without
  // emitting a guaranteed-failing NumberOrOddball speculation check.
  const s = "" + x;
  return [isFinite(s), isNaN(s)];
}

function checkKnownHeapObject(useObj, box) {
  // Union of JSReceiver and HeapNumber: tagged, cannot be Smi.
  const v = useObj ? { a: 1 } : box.v;
  return [Number.isFinite(v), Number.isNaN(v)];
}

function checkFloat64Alt(x) {
  return [
    x + 0.5,
    Number.isFinite(x),
    Number.isNaN(x),
    isFinite(x),
    isNaN(x),
  ];
}

function checkInt32Alt(ta, idx) {
  // OOB-handling TypedArray keyed load populates KNA's int32 alternative on a
  // Number-typed (non-Smi) tagged parameter without deopting on 0x7fffffff.
  return [
    ta[idx],
    Number.isFinite(idx),
    Number.isNaN(idx),
    isFinite(idx),
    isNaN(idx),
  ];
}

const numBox = { v: 1 };
numBox.v = 1.5;

function checkKnownNumber(box, useSmi) {
  const n = useSmi ? 7 : box.v;
  return [Number.isFinite(n), Number.isNaN(n), isFinite(n), isNaN(n)];
}

function checkKnownOddballs(flag) {
  const b = flag ? true : false;
  return [
    isFinite(null),
    isNaN(null),
    isFinite(undefined),
    isNaN(undefined),
    isFinite(b),
    isNaN(b),
    Number.isFinite(null),
    Number.isNaN(null),
    Number.isFinite(undefined),
    Number.isNaN(undefined),
    Number.isFinite(b),
    Number.isNaN(b),
  ];
}

function checkNoArgs() {
  return [Number.isFinite(), Number.isNaN(), isFinite(), isNaN()];
}

function checkExtraArgSideEffect(x) {
  let count = 0;
  const r1 = Number.isFinite(x, ++count);
  const r2 = Number.isNaN(x, ++count);
  const r3 = isFinite(x, ++count);
  const r4 = isNaN(x, ++count);
  return [r1, r2, r3, r4, count];
}

function checkConstants() {
  return [
    Number.isFinite(0),
    Number.isFinite(-0.0),
    Number.isFinite(1.5),
    Number.isFinite(Infinity),
    Number.isFinite(-Infinity),
    Number.isFinite(NaN),
    Number.isNaN(0),
    Number.isNaN(Infinity),
    Number.isNaN(NaN),
    isFinite(0),
    isFinite(1.5),
    isFinite(Infinity),
    isFinite(-Infinity),
    isFinite(NaN),
    isNaN(0),
    isNaN(Infinity),
    isNaN(NaN),
  ];
}

function checkGlobalIsFiniteSpeculative(x) {
  return isFinite(x);
}

function checkGlobalIsNaNSpeculative(x) {
  return isNaN(x);
}

function checkHotLoop(arr, obj) {
  let sum = 0.0;
  for (let i = 0; i < arr.length; ++i) {
    const s = obj.scale;
    const v = arr[i];
    if (!isFinite(v)) continue;
    if (Number.isNaN(v)) continue;
    sum += v * obj.scale + s;
  }
  return sum;
}

const holey = [1.0, 2.5, , -0.0, NaN, Infinity, -Infinity];
const smiArr = [1, 2, 3];
const ta = new Uint8Array(16);
const f64Arr = new Float64Array([1.5, NaN, Infinity, -Infinity, 2.5, -0.0]);
const scaleObj = { scale: 2.0 };

const allFns = [
  checkNumberIsFiniteTagged,
  checkNumberIsNaNTagged,
  checkNumberIsFiniteFloat64,
  checkNumberIsNaNFloat64,
  checkGlobalIsFiniteFloat64,
  checkGlobalIsNaNFloat64,
  checkNegatedValues,
  checkBranchesFloat64,
  checkInt32,
  checkUint32,
  checkIntPtr,
  checkHoleyDouble,
  checkUndefinedDoublePhi,
  checkSpecialNanBits,
  checkNumberOrOddballAlt,
  checkKnownSmi,
  checkNonNumber,
  checkNonNumberGlobal,
  checkKnownHeapObject,
  checkFloat64Alt,
  checkInt32Alt,
  checkKnownNumber,
  checkKnownOddballs,
  checkNoArgs,
  checkExtraArgSideEffect,
  checkConstants,
  checkHotLoop,
];

for (const fn of allFns) {
  %PrepareFunctionForOptimization(fn);
}

const holeNanDv = new DataView(new ArrayBuffer(8));
holeNanDv.setBigUint64(0, 0xfff7fffffff7ffffn, true);
const undefNanDv = new DataView(new ArrayBuffer(8));
undefNanDv.setBigUint64(0, 0xfff6fffffff6ffffn, true);
const finiteDv = new DataView(new ArrayBuffer(8));
finiteDv.setFloat64(0, 3.5, true);

function runCoreTests() {
  const finiteNumbers = [
    0, 42, -100, 0x3fffffff, -0x40000000, 0x7fffffff, -0x80000000, -0.0,
    1e20, Number.MAX_SAFE_INTEGER, Number.MAX_SAFE_INTEGER + 1,
    Number.MIN_SAFE_INTEGER, Number.MAX_VALUE, -Number.MAX_VALUE,
    Number.MIN_VALUE, -Number.MIN_VALUE, 3.14, -0.5,
  ];
  for (const v of finiteNumbers) {
    assertTrue(checkNumberIsFiniteTagged(v));
    assertFalse(checkNumberIsNaNTagged(v));
  }

  assertFalse(checkNumberIsFiniteTagged(NaN));
  assertFalse(checkNumberIsFiniteTagged(Infinity));
  assertFalse(checkNumberIsFiniteTagged(-Infinity));
  assertTrue(checkNumberIsNaNTagged(NaN));
  assertFalse(checkNumberIsNaNTagged(Infinity));
  assertFalse(checkNumberIsNaNTagged(-Infinity));

  const nonNumbers = [
    undefined, null, "42", "NaN", "abc", "", true, false, {},
    new Number(42), new Number(NaN), Symbol("s"), 42n,
  ];
  for (const v of nonNumbers) {
    assertFalse(checkNumberIsFiniteTagged(v));
    assertFalse(checkNumberIsNaNTagged(v));
  }

  assertTrue(checkNumberIsFiniteFloat64(1.25, 2.75));
  assertTrue(checkNumberIsFiniteFloat64(-0.0, -0.0));
  assertTrue(checkNumberIsFiniteFloat64(Number.MAX_VALUE, 0.0));
  assertTrue(checkNumberIsFiniteFloat64(Number.MIN_VALUE, 0.0));
  assertFalse(checkNumberIsFiniteFloat64(Infinity, 1.0));
  assertFalse(checkNumberIsFiniteFloat64(-Infinity, 1.0));
  assertFalse(checkNumberIsFiniteFloat64(NaN, 1.0));
  assertFalse(checkNumberIsFiniteFloat64(Infinity, -Infinity));

  assertFalse(checkNumberIsNaNFloat64(1.25, 2.75));
  assertFalse(checkNumberIsNaNFloat64(-0.0, -0.0));
  assertFalse(checkNumberIsNaNFloat64(Infinity, 1.0));
  assertFalse(checkNumberIsNaNFloat64(-Infinity, 1.0));
  assertTrue(checkNumberIsNaNFloat64(NaN, 1.0));
  assertTrue(checkNumberIsNaNFloat64(Infinity, -Infinity));

  assertTrue(checkGlobalIsFiniteFloat64(1.25, 2.75));
  assertFalse(checkGlobalIsFiniteFloat64(Infinity, 1.0));
  assertFalse(checkGlobalIsFiniteFloat64(-Infinity, 1.0));
  assertFalse(checkGlobalIsFiniteFloat64(NaN, 1.0));

  assertFalse(checkGlobalIsNaNFloat64(1.25, 2.75));
  assertFalse(checkGlobalIsNaNFloat64(Infinity, 1.0));
  assertFalse(checkGlobalIsNaNFloat64(-Infinity, 1.0));
  assertTrue(checkGlobalIsNaNFloat64(NaN, 1.0));

  assertEquals([false, true, false, true], checkNegatedValues(1.5, 2.5));
  assertEquals([true, true, true, true], checkNegatedValues(Infinity, 1.0));
  assertEquals([true, false, true, false], checkNegatedValues(NaN, 1.0));

  // Finite: isFinite=1|64, !isNaN/===false=16|32|1024|2048
  assertEquals(1 | 16 | 32 | 64 | 1024 | 2048, checkBranchesFloat64(1.5, 2.5));
  // Infinity: !isFinite/===false=2|4|128|256, !isNaN/===false=16|32|1024|2048
  assertEquals(
      2 | 4 | 16 | 32 | 128 | 256 | 1024 | 2048,
      checkBranchesFloat64(Infinity, 1.0));
  assertEquals(
      2 | 4 | 16 | 32 | 128 | 256 | 1024 | 2048,
      checkBranchesFloat64(-Infinity, 1.0));
  // NaN: !isFinite/===false=2|4|128|256, isNaN=8|512
  assertEquals(2 | 4 | 8 | 128 | 256 | 512, checkBranchesFloat64(NaN, 1.0));

  assertEquals([true, false, true, false], checkInt32(12345));
  assertEquals([true, false, true, false], checkUint32(0xffffffff));
  assertEquals([true, false, true, false], checkIntPtr(ta));
  assertEquals([true, false, true, false], checkKnownSmi(smiArr, 1));
  assertEquals([false, false], checkNonNumber(1));
  assertEquals([true, false], checkNonNumberGlobal("42"));
  assertEquals([false, true], checkNonNumberGlobal("abc"));

  assertEquals([false, false], checkKnownHeapObject(true, numBox));
  assertEquals([true, false], checkKnownHeapObject(false, { v: 1.5 }));
  assertEquals([false, false], checkKnownHeapObject(false, { v: Infinity }));
  assertEquals([false, true], checkKnownHeapObject(false, { v: NaN }));

  assertEquals([4.5, true, false, true, false], checkFloat64Alt(4.0));
  assertEquals([Infinity, false, false, false, false],
               checkFloat64Alt(Infinity));
  assertEquals([NaN, false, true, false, true], checkFloat64Alt(NaN));

  assertEquals([0, true, false, true, false], checkInt32Alt(ta, 0));
  assertEquals([undefined, true, false, true, false],
               checkInt32Alt(ta, 0x7fffffff));

  assertEquals([true, false, true, false], checkKnownNumber({ v: 4.0 }, false));
  assertEquals([false, false, false, false],
               checkKnownNumber({ v: Infinity }, false));
  assertEquals([false, true, false, true], checkKnownNumber({ v: NaN }, false));
  assertEquals([true, false, true, false], checkKnownNumber({ v: 1.5 }, true));

  assertEquals(
      [true, false, false, true, true, false,
       false, false, false, false, false, false],
      checkKnownOddballs(true));
  assertEquals(
      [true, false, false, true, true, false,
       false, false, false, false, false, false],
      checkKnownOddballs(false));

  // Holey double elements: hole/undefined must have Number.isNaN === false
  // and global isNaN === true, while real NaN has both === true.
  assertEquals([true, false, true, false, 1.0], checkHoleyDouble(holey, 0));
  assertEquals([true, false, true, false, 2.5], checkHoleyDouble(holey, 1));
  assertEquals([false, false, false, true, undefined],
               checkHoleyDouble(holey, 2));
  assertEquals([true, false, true, false, -0.0], checkHoleyDouble(holey, 3));
  assertEquals([false, true, false, true, NaN], checkHoleyDouble(holey, 4));
  assertEquals([false, false, false, false, Infinity],
               checkHoleyDouble(holey, 5));
  assertEquals([false, false, false, false, -Infinity],
               checkHoleyDouble(holey, 6));

  assertEquals([false, false, false, true],
               checkUndefinedDoublePhi(true, 1.0, 2.0));
  assertEquals([true, false, true, false],
               checkUndefinedDoublePhi(false, 1.0, 2.5));
  assertEquals([false, true, false, true],
               checkUndefinedDoublePhi(false, NaN, 1.0));
  assertEquals([false, false, false, false],
               checkUndefinedDoublePhi(false, Infinity, 1.0));

  assertEquals([false, true, false, true, false, true, false, true],
               checkSpecialNanBits(holeNanDv, false));
  assertEquals([false, true, false, true, false, false, false, true],
               checkSpecialNanBits(holeNanDv, true));
  assertEquals([false, true, false, true, false, true, false, true],
               checkSpecialNanBits(undefNanDv, false));
  assertEquals([false, true, false, true, false, false, false, true],
               checkSpecialNanBits(undefNanDv, true));
  assertEquals([true, false, true, false, true, false, true, false],
               checkSpecialNanBits(finiteDv, false));
  assertEquals([true, false, true, false, false, false, false, true],
               checkSpecialNanBits(finiteDv, true));

  assertEquals([2.5, 2, true, false], checkNumberOrOddballAlt(2));
  assertEquals([0.5, 0, false, false], checkNumberOrOddballAlt(null));
  assertEquals([1.5, 1, false, false], checkNumberOrOddballAlt(true));
  assertEquals([0.5, 0, false, false], checkNumberOrOddballAlt(false));
  assertEquals([NaN, 0, false, false], checkNumberOrOddballAlt(undefined));

  assertEquals([false, false, false, true], checkNoArgs());
  assertEquals([true, false, true, false, 4], checkExtraArgSideEffect(1.5));
  assertEquals([false, true, false, true, 4], checkExtraArgSideEffect(NaN));
  assertEquals(
      [true, true, true, false, false, false,
       false, false, true,
       true, true, false, false, false,
       false, false, true],
      checkConstants());

  // 1.5 * 2 + 2 + 2.5 * 2 + 2 + (-0.0) * 2 + 2 = 5 + 7 + 2 = 14
  assertEquals(14.0, checkHotLoop(f64Arr, scaleObj));
}

runCoreTests();
runCoreTests();

for (const fn of allFns) {
  %OptimizeMaglevOnNextCall(fn);
}

runCoreTests();

for (const fn of allFns) {
  assertMaglevved(fn);
}

// Test speculative global isFinite / isNaN: stays Maglevved on Numbers and
// Oddballs, deopts cleanly on Strings/Objects/Symbols/BigInts, and does not
// deopt-loop after recompilation.
%PrepareFunctionForOptimization(checkGlobalIsFiniteSpeculative);
%PrepareFunctionForOptimization(checkGlobalIsNaNSpeculative);

function runGlobalSpeculativeNumbersAndOddballs() {
  assertTrue(checkGlobalIsFiniteSpeculative(0));
  assertTrue(checkGlobalIsFiniteSpeculative(-0.0));
  assertTrue(checkGlobalIsFiniteSpeculative(3.14));
  assertTrue(checkGlobalIsFiniteSpeculative(null));
  assertTrue(checkGlobalIsFiniteSpeculative(true));
  assertTrue(checkGlobalIsFiniteSpeculative(false));
  assertFalse(checkGlobalIsFiniteSpeculative(undefined));
  assertFalse(checkGlobalIsFiniteSpeculative(Infinity));
  assertFalse(checkGlobalIsFiniteSpeculative(-Infinity));
  assertFalse(checkGlobalIsFiniteSpeculative(NaN));

  assertFalse(checkGlobalIsNaNSpeculative(0));
  assertFalse(checkGlobalIsNaNSpeculative(-0.0));
  assertFalse(checkGlobalIsNaNSpeculative(3.14));
  assertFalse(checkGlobalIsNaNSpeculative(null));
  assertFalse(checkGlobalIsNaNSpeculative(true));
  assertFalse(checkGlobalIsNaNSpeculative(false));
  assertTrue(checkGlobalIsNaNSpeculative(undefined));
  assertFalse(checkGlobalIsNaNSpeculative(Infinity));
  assertFalse(checkGlobalIsNaNSpeculative(-Infinity));
  assertTrue(checkGlobalIsNaNSpeculative(NaN));
}

runGlobalSpeculativeNumbersAndOddballs();
%OptimizeMaglevOnNextCall(checkGlobalIsFiniteSpeculative);
%OptimizeMaglevOnNextCall(checkGlobalIsNaNSpeculative);
runGlobalSpeculativeNumbersAndOddballs();
assertMaglevved(checkGlobalIsFiniteSpeculative);
assertMaglevved(checkGlobalIsNaNSpeculative);

// Trigger speculation failure with non-NumberOrOddball values.
let valueOfCalls = 0;
const finiteObj = { valueOf() { ++valueOfCalls; return 42; } };
const nanObj = { valueOf() { ++valueOfCalls; return NaN; } };

assertTrue(checkGlobalIsFiniteSpeculative("42"));
assertFalse(checkGlobalIsFiniteSpeculative("abc"));
assertTrue(checkGlobalIsFiniteSpeculative(""));
assertTrue(checkGlobalIsFiniteSpeculative(finiteObj));
assertFalse(checkGlobalIsFiniteSpeculative(nanObj));
assertThrows(() => checkGlobalIsFiniteSpeculative(Symbol()), TypeError);
assertThrows(() => checkGlobalIsFiniteSpeculative(1n), TypeError);

assertFalse(checkGlobalIsNaNSpeculative("42"));
assertTrue(checkGlobalIsNaNSpeculative("abc"));
assertFalse(checkGlobalIsNaNSpeculative(""));
assertFalse(checkGlobalIsNaNSpeculative(finiteObj));
assertTrue(checkGlobalIsNaNSpeculative(nanObj));
assertThrows(() => checkGlobalIsNaNSpeculative(Symbol()), TypeError);
assertThrows(() => checkGlobalIsNaNSpeculative(1n), TypeError);
assertEquals(4, valueOfCalls);

// Re-optimize after speculation failure: no deopt loop on strings/objects.
%OptimizeMaglevOnNextCall(checkGlobalIsFiniteSpeculative);
%OptimizeMaglevOnNextCall(checkGlobalIsNaNSpeculative);
assertTrue(checkGlobalIsFiniteSpeculative("42"));
assertFalse(checkGlobalIsFiniteSpeculative("abc"));
assertTrue(checkGlobalIsFiniteSpeculative(finiteObj));
assertFalse(checkGlobalIsNaNSpeculative("42"));
assertTrue(checkGlobalIsNaNSpeculative("abc"));
assertTrue(checkGlobalIsNaNSpeculative(nanObj));
assertEquals(6, valueOfCalls);
assertMaglevved(checkGlobalIsFiniteSpeculative);
assertMaglevved(checkGlobalIsNaNSpeculative);

// After speculation is disabled, a statically known NumberOrOddball input must
// still inline cleanly without deopting.
function checkGlobalIsFiniteNoSpecKnown(flag, x) {
  const v = flag ? x : (x ? null : 1.5);
  return isFinite(v);
}
function checkGlobalIsNaNNoSpecKnown(flag, x) {
  const v = flag ? x : (x ? undefined : 1.5);
  return isNaN(v);
}
%PrepareFunctionForOptimization(checkGlobalIsFiniteNoSpecKnown);
%PrepareFunctionForOptimization(checkGlobalIsNaNNoSpecKnown);
assertTrue(checkGlobalIsFiniteNoSpecKnown(false, 1));
assertFalse(checkGlobalIsNaNNoSpecKnown(false, 0));
%OptimizeMaglevOnNextCall(checkGlobalIsFiniteNoSpecKnown);
%OptimizeMaglevOnNextCall(checkGlobalIsNaNNoSpecKnown);
// Disable speculation via string input.
assertTrue(checkGlobalIsFiniteNoSpecKnown(true, "42"));
assertTrue(checkGlobalIsNaNNoSpecKnown(true, "abc"));
// Re-optimize with speculation disabled: both known-NumberOrOddball and string
// paths stay Maglevved.
%OptimizeMaglevOnNextCall(checkGlobalIsFiniteNoSpecKnown);
%OptimizeMaglevOnNextCall(checkGlobalIsNaNNoSpecKnown);
assertTrue(checkGlobalIsFiniteNoSpecKnown(false, 1));
assertTrue(checkGlobalIsFiniteNoSpecKnown(false, 0));
assertTrue(checkGlobalIsFiniteNoSpecKnown(true, "42"));
assertTrue(checkGlobalIsNaNNoSpecKnown(false, 1));
assertFalse(checkGlobalIsNaNNoSpecKnown(false, 0));
assertTrue(checkGlobalIsNaNNoSpecKnown(true, "abc"));
assertMaglevved(checkGlobalIsFiniteNoSpecKnown);
assertMaglevved(checkGlobalIsNaNNoSpecKnown);

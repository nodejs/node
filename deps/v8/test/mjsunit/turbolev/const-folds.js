// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

const buf = new ArrayBuffer(16);
const view = new DataView(buf);
const bytes = new Uint8Array(buf);
bytes[0] = 0x12;
bytes[1] = 0x34;
bytes[2] = 0x56;
bytes[3] = 0x78;
const kBigEndianI32 = 0x12345678;
const kLittleEndianI32 = 0x78563412;

const kObj = {};
const undetectable = %GetUndetectable();
const kBigZero = 0n;
const kBigOne = 1n;
const kBigNegOne = -1n;
const kBigPow64 = 1n << 64n;
const kBigLarge = 1n << 128n;
const kBigNegLarge = -(1n << 128n);

// DataView constant endianness across all JS truthy and falsy constant kinds.
function dvConstTruthyFalsy(dv) {
  assertEquals(kLittleEndianI32, dv.getInt32(0, true));
  assertEquals(kBigEndianI32, dv.getInt32(0, false));
  assertEquals(kBigEndianI32, dv.getInt32(0, undefined));
  assertEquals(kBigEndianI32, dv.getInt32(0, null));
  assertEquals(kBigEndianI32, dv.getInt32(0, 0));
  assertEquals(kLittleEndianI32, dv.getInt32(0, 1));
  assertEquals(kLittleEndianI32, dv.getInt32(0, -1));
  assertEquals(kBigEndianI32, dv.getInt32(0, -0.0));
  assertEquals(kBigEndianI32, dv.getInt32(0, NaN));
  assertEquals(kLittleEndianI32, dv.getInt32(0, 1.5));
  assertEquals(kLittleEndianI32, dv.getInt32(0, 5e-324));
  assertEquals(kLittleEndianI32, dv.getInt32(0, Infinity));
  assertEquals(kLittleEndianI32, dv.getInt32(0, -Infinity));
  assertEquals(kBigEndianI32, dv.getInt32(0, ''));
  assertEquals(kLittleEndianI32, dv.getInt32(0, 'false'));
  assertEquals(kBigEndianI32, dv.getInt32(0, kBigZero));
  assertEquals(kLittleEndianI32, dv.getInt32(0, kBigOne));
  assertEquals(kLittleEndianI32, dv.getInt32(0, kBigNegOne));
  assertEquals(kLittleEndianI32, dv.getInt32(0, kBigPow64));
  assertEquals(kLittleEndianI32, dv.getInt32(0, kBigLarge));
  assertEquals(kLittleEndianI32, dv.getInt32(0, kBigNegLarge));
  assertEquals(kLittleEndianI32, dv.getInt32(0, kObj));
  assertEquals(kBigEndianI32, dv.getInt32(0, undetectable));
  return dv.getUint32(0, true) + dv.getUint32(0, false);
}

%PrepareFunctionForOptimization(dvConstTruthyFalsy);
const dvSum = dvConstTruthyFalsy(view);
%OptimizeFunctionOnNextCall(dvConstTruthyFalsy);
assertEquals(dvSum, dvConstTruthyFalsy(view));
assertOptimized(dvConstTruthyFalsy);

// DataView int32 and float64 store and load with constant endianness.
function dvRoundTrip(dv, x) {
  dv.setInt32(4, 0x01020304, true);
  assertEquals(0x04030201, dv.getInt32(4, false));
  dv.setFloat64(8, x, true);
  const le = dv.getFloat64(8, true);
  dv.setFloat64(8, x, false);
  const be = dv.getFloat64(8, false);
  return le + be;
}

%PrepareFunctionForOptimization(dvRoundTrip);
assertEquals(6.5, dvRoundTrip(view, 3.25));
%OptimizeFunctionOnNextCall(dvRoundTrip);
assertEquals(6.5, dvRoundTrip(view, 3.25));
assertOptimized(dvRoundTrip);

// Boolean and non-bit expressions feeding DataView ToBoolean truncation.
function dvBooleanExpressions(dv, a, b, nonBit, exp1, exp2, exp3) {
  const cond = a < b;
  assertEquals(exp1, dv.getInt32(0, cond));
  assertEquals(exp2, dv.getInt32(0, !cond));
  assertEquals(exp3, dv.getInt32(0, Boolean(nonBit | 0)));
}

%PrepareFunctionForOptimization(dvBooleanExpressions);
dvBooleanExpressions(view, 1, 2, 42,
                     kLittleEndianI32, kBigEndianI32, kLittleEndianI32);
dvBooleanExpressions(view, 5, 2, 0,
                     kBigEndianI32, kLittleEndianI32, kBigEndianI32);
%OptimizeFunctionOnNextCall(dvBooleanExpressions);
dvBooleanExpressions(view, 1, 2, 42,
                     kLittleEndianI32, kBigEndianI32, kLittleEndianI32);
dvBooleanExpressions(view, 5, 2, 0,
                     kBigEndianI32, kLittleEndianI32, kBigEndianI32);
dvBooleanExpressions(view, -3, 0, -7,
                     kLittleEndianI32, kBigEndianI32, kLittleEndianI32);
assertOptimized(dvBooleanExpressions);

// Float64SameValue and Float64IsNaN feeding DataView ToBit truncation.
function dvSameValueExpressions(dv, x, y) {
  const sameXY = dv.getInt32(0, Object.is(+x, +y));
  const notSameXY = dv.getInt32(0, !Object.is(+x, +y));
  const isNaNX = dv.getInt32(0, Object.is(+x, NaN));
  const isNegZeroX = dv.getInt32(0, Object.is(+x, -0.0));
  const isPosZeroX = dv.getInt32(0, Object.is(+x, 0.0));
  const isNormalX = dv.getInt32(0, Object.is(+x, 1.5));
  return sameXY + notSameXY + isNaNX + isNegZeroX + isPosZeroX + isNormalX;
}

%PrepareFunctionForOptimization(dvSameValueExpressions);
const kExpXY = (b) => (b ? kLittleEndianI32 : kBigEndianI32);
function expectedDvSameValue(x, y) {
  const same = Object.is(x, y);
  return kExpXY(same) + kExpXY(!same) + kExpXY(Object.is(x, NaN)) +
      kExpXY(Object.is(x, -0.0)) + kExpXY(Object.is(x, 0.0)) +
      kExpXY(Object.is(x, 1.5));
}

assertEquals(expectedDvSameValue(0.0, 0.0),
             dvSameValueExpressions(view, 0.0, 0.0));
assertEquals(expectedDvSameValue(0.0, -0.0),
             dvSameValueExpressions(view, 0.0, -0.0));
assertEquals(expectedDvSameValue(-0.0, -0.0),
             dvSameValueExpressions(view, -0.0, -0.0));
assertEquals(expectedDvSameValue(NaN, NaN),
             dvSameValueExpressions(view, NaN, NaN));
assertEquals(expectedDvSameValue(1.5, 2.5),
             dvSameValueExpressions(view, 1.5, 2.5));
%OptimizeFunctionOnNextCall(dvSameValueExpressions);
assertEquals(expectedDvSameValue(0.0, 0.0),
             dvSameValueExpressions(view, 0.0, 0.0));
assertEquals(expectedDvSameValue(0.0, -0.0),
             dvSameValueExpressions(view, 0.0, -0.0));
assertEquals(expectedDvSameValue(-0.0, -0.0),
             dvSameValueExpressions(view, -0.0, -0.0));
assertEquals(expectedDvSameValue(NaN, NaN),
             dvSameValueExpressions(view, NaN, NaN));
assertEquals(expectedDvSameValue(NaN, 1.5),
             dvSameValueExpressions(view, NaN, 1.5));
assertEquals(expectedDvSameValue(1.5, 1.5),
             dvSameValueExpressions(view, 1.5, 1.5));
assertEquals(expectedDvSameValue(1.5, 2.5),
             dvSameValueExpressions(view, 1.5, 2.5));
assertOptimized(dvSameValueExpressions);

// Unary plus gives x a Number type so Object.is with zero or NaN lowers to
// Float64SameValue.
function sameValPosZero(x) { return Object.is(+x, 0.0); }
function sameValPosZeroLeft(x) { return Object.is(0.0, +x); }
function sameValNegZero(x) { return Object.is(+x, -0.0); }
function sameValNegZeroLeft(x) { return Object.is(-0.0, +x); }
function sameValNaN(x) { return Object.is(+x, NaN); }
function sameValNaNLeft(x) { return Object.is(NaN, +x); }
function sameValNormal(x) { return Object.is(+x, 1.5); }
function sameValNormalLeft(x) { return Object.is(1.5, +x); }

for (const fn of [sameValPosZero, sameValPosZeroLeft, sameValNegZero,
                  sameValNegZeroLeft, sameValNaN, sameValNaNLeft,
                  sameValNormal, sameValNormalLeft]) {
  %PrepareFunctionForOptimization(fn);
  fn(1.5);
  fn(0.0);
  fn(-0.0);
  fn(NaN);
  fn(Infinity);
  fn(-Infinity);
  %OptimizeFunctionOnNextCall(fn);
}

for (const fn of [sameValPosZero, sameValPosZeroLeft]) {
  assertTrue(fn(0.0));
  assertFalse(fn(-0.0));
  assertFalse(fn(NaN));
  assertFalse(fn(5e-324));
  assertOptimized(fn);
}

for (const fn of [sameValNegZero, sameValNegZeroLeft]) {
  assertTrue(fn(-0.0));
  assertFalse(fn(0.0));
  assertFalse(fn(NaN));
  assertFalse(fn(-5e-324));
  assertOptimized(fn);
}

for (const fn of [sameValNaN, sameValNaNLeft]) {
  assertTrue(fn(NaN));
  assertTrue(fn(0 / 0));
  assertFalse(fn(0.0));
  assertFalse(fn(-0.0));
  assertFalse(fn(1.5));
  assertFalse(fn(Infinity));
  assertOptimized(fn);
}

for (const fn of [sameValNormal, sameValNormalLeft]) {
  assertTrue(fn(1.5));
  assertFalse(fn(-1.5));
  assertFalse(fn(0.0));
  assertFalse(fn(-0.0));
  assertFalse(fn(NaN));
  assertFalse(fn(Infinity));
  assertOptimized(fn);
}

// Constant operands to Object.is through an inlined helper.
function sameValHelper(a, b) { return Object.is(+a, +b); }
function sameValBothConst() {
  assertTrue(sameValHelper(0.0, 0.0));
  assertTrue(sameValHelper(-0.0, -0.0));
  assertFalse(sameValHelper(0.0, -0.0));
  assertFalse(sameValHelper(-0.0, 0.0));
  assertTrue(sameValHelper(NaN, NaN));
  assertFalse(sameValHelper(NaN, 0.0));
  assertFalse(sameValHelper(0.0, NaN));
  assertTrue(sameValHelper(1.5, 1.5));
  assertFalse(sameValHelper(1.5, 2.5));
}

%PrepareFunctionForOptimization(sameValHelper);
%PrepareFunctionForOptimization(sameValBothConst);
sameValBothConst();
%OptimizeFunctionOnNextCall(sameValBothConst);
sameValBothConst();
assertOptimized(sameValBothConst);

// Script-scope let bindings emit CheckFloat64SameValue in Turbolev.
let constNegZero = -0.0;
let constPosZero = 0.0;
let constNaN = NaN;
let constNormal = 1.5;

function writeConstNegZero(x) {
  constNegZero = x;
  return constNegZero;
}
%PrepareFunctionForOptimization(writeConstNegZero);
assertTrue(Object.is(writeConstNegZero(-0.0), -0.0));
%OptimizeFunctionOnNextCall(writeConstNegZero);
assertTrue(Object.is(writeConstNegZero(-0.0), -0.0));
assertOptimized(writeConstNegZero);
assertTrue(Object.is(writeConstNegZero(0.0), 0.0));

function writeConstPosZero(x) {
  constPosZero = x;
  return constPosZero;
}
%PrepareFunctionForOptimization(writeConstPosZero);
assertTrue(Object.is(writeConstPosZero(0.0), 0.0));
%OptimizeFunctionOnNextCall(writeConstPosZero);
assertTrue(Object.is(writeConstPosZero(0.0), 0.0));
assertOptimized(writeConstPosZero);
assertTrue(Object.is(writeConstPosZero(-0.0), -0.0));

function writeConstNaN(x) {
  constNaN = x;
  return constNaN;
}
%PrepareFunctionForOptimization(writeConstNaN);
assertTrue(Object.is(writeConstNaN(NaN), NaN));
%OptimizeFunctionOnNextCall(writeConstNaN);
assertTrue(Object.is(writeConstNaN(0 / 0), NaN));
assertOptimized(writeConstNaN);
assertEquals(2.5, writeConstNaN(2.5));

function writeConstNormal(x) {
  constNormal = x;
  return constNormal;
}
%PrepareFunctionForOptimization(writeConstNormal);
assertEquals(1.5, writeConstNormal(1.5));
%OptimizeFunctionOnNextCall(writeConstNormal);
assertEquals(1.5, writeConstNormal(1.5));
assertOptimized(writeConstNormal);
assertEquals(3.5, writeConstNormal(3.5));

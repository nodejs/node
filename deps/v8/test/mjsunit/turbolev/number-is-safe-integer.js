// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan

function checkInt32(x) {
  const result = Number.isSafeInteger(x | 0);
  %TurbofanStaticAssert(result);
  return result;
}

function checkUint32(x) {
  const result = Number.isSafeInteger(x >>> 0);
  %TurbofanStaticAssert(result);
  return result;
}

function checkSmi(array) {
  const result = Number.isSafeInteger(array[0]);
  %TurbofanStaticAssert(result);
  return result;
}

function checkMissing() {
  const result = Number.isSafeInteger();
  %TurbofanStaticAssert(result === false);
  return result;
}

function checkNonNumber() {
  const result = Number.isSafeInteger("42");
  %TurbofanStaticAssert(result === false);
  return result;
}

function checkTruncatedAlternative(x) {
  return (x | 0) === 1 && Number.isSafeInteger(x);
}

for (const [fn, input, expected] of [
  [checkInt32, -0x80000000, true],
  [checkUint32, -1, true],
  [checkSmi, [-42], true],
  [checkMissing, undefined, false],
  [checkNonNumber, undefined, false],
  [checkTruncatedAlternative, 1.5, false],
]) {
  %PrepareFunctionForOptimization(fn);
  assertSame(expected, fn(input));
  assertSame(expected, fn(input));

  %OptimizeFunctionOnNextCall(fn);
  assertSame(expected, fn(input));
  assertOptimized(fn);
}

function checkInt32Alternative(array, index) {
  // The typed array access records an exact Int32 alternative for index.
  const value = array[index];
  const result = Number.isSafeInteger(index);
  %TurbofanStaticAssert(result);
  return [value, result];
}

const typedArray = new Uint8Array([42]);
%PrepareFunctionForOptimization(checkInt32Alternative);
assertEquals([42, true], checkInt32Alternative(typedArray, 0));
assertEquals([undefined, true], checkInt32Alternative(typedArray, 0x7fffffff));

%OptimizeFunctionOnNextCall(checkInt32Alternative);
assertEquals([42, true], checkInt32Alternative(typedArray, 0));
assertEquals([undefined, true], checkInt32Alternative(typedArray, 0x7fffffff));
assertOptimized(checkInt32Alternative);

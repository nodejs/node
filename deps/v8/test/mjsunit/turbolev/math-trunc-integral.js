// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan

// Truncation is an identity for integral inputs, so these comparisons must
// fold to true.
function truncInt32(x) {
  const integer = x | 0;
  const result = Math.trunc(integer);
  %TurbofanStaticAssert(result === integer);
  return result;
}

function truncUint32(x) {
  const integer = x >>> 0;
  const result = Math.trunc(integer);
  // Compare the Word32 representations here. The returned Number is checked
  // against the full unsigned value below.
  %TurbofanStaticAssert((result | 0) === (integer | 0));
  return result;
}

function truncSmi(array) {
  const integer = array[0];
  const result = Math.trunc(integer);
  %TurbofanStaticAssert(result === integer);
  return result;
}

for (const [fn, input, expected] of [
  [truncInt32, -0x80000000, -0x80000000],
  [truncUint32, -1, 0xffffffff],
  [truncSmi, [-42], -42],
]) {
  %PrepareFunctionForOptimization(fn);
  assertEquals(expected, fn(input));
  assertEquals(expected, fn(input));

  %OptimizeFunctionOnNextCall(fn);
  assertEquals(expected, fn(input));
  assertOptimized(fn);
}

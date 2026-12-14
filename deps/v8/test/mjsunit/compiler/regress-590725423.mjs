// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const max_capacity = d8.constants.maxFixedArrayCapacity;
const chunk = new Array(1 << 16).fill(1);
const parts = new Array(max_capacity / chunk.length - 1).fill(chunk);
parts.push(new Array(chunk.length - 2).fill(1));
const big = [].concat(...parts);

// 4 initial arrays covering PACKED_SMI, PACKED_DOUBLE, PACKED_ELEMENTS, and
// HOLEY_SMI; together with the hole in `[...a, 1, , 2]`, StaInArrayLiteral
// sees >= 5 maps and becomes megamorphic.
const seeds = [[1], [1.5], [{}], new Array(1).fill(1)];

// 1. Direct try/catch/finally around megamorphic StaInArrayLiteral.
function direct(a) {
  let caught = false;
  let finally_ran = false;
  try {
    return [...a, 1, , 2].length;
  } catch (e) {
    caught = e instanceof RangeError;
  } finally {
    finally_ran = true;
  }
  assertTrue(caught);
  assertTrue(finally_ran);
}

%PrepareFunctionForOptimization(direct);
for (const s of seeds) direct(s);
%OptimizeFunctionOnNextCall(direct);
direct([1]);
direct(big);

// 2. Inlined callee with megamorphic StaInArrayLiteral inside caller's try.
function inner(a) {
  return [...a, 1, , 2].length;
}

function inlined(a) {
  let caught = false;
  let finally_ran = false;
  try {
    return inner(a);
  } catch (e) {
    caught = e instanceof RangeError;
  } finally {
    finally_ran = true;
  }
  assertTrue(caught);
  assertTrue(finally_ran);
}

%PrepareFunctionForOptimization(inner);
%PrepareFunctionForOptimization(inlined);
for (const s of seeds) inlined(s);
%OptimizeFunctionOnNextCall(inlined);
inlined([1]);
inlined(big);

// 3. Monomorphic StaInArrayLiteral inside try/catch/finally (reduced by
// JSNativeContextSpecialization, which must cleanly handle IfException).
function monomorphic(a) {
  let caught = false;
  let finally_ran = false;
  try {
    return [...a, 1, , 2].length;
  } catch (e) {
    caught = e instanceof RangeError;
  } finally {
    finally_ran = true;
  }
  assertTrue(caught);
  assertTrue(finally_ran);
}

%PrepareFunctionForOptimization(monomorphic);
monomorphic([1]);
monomorphic([2]);
%OptimizeFunctionOnNextCall(monomorphic);
monomorphic([1]);
monomorphic(big);

// 4. OSR-compiled module body with top-level await.
let caught = 0;
let fin = 0;
for (let i = 0; i < 200; i++) {
  if (i === 50 || i === 100) %OptimizeOsr();
  const a = i === 199 ? big : seeds[i & 3];
  try {
    [...a, 1, , 2];
  } catch (e) {
    assertTrue(e instanceof RangeError);
    caught++;
  } finally {
    fin++;
  }
}
assertEquals(1, caught);
assertEquals(200, fin);

await 0;

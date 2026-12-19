// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --mock-arraybuffer-allocator

const INT32_MIN = -2147483648;
const INT32_MAX = 2147483647;

// Each call compiles a new function, so that its first out-of-bounds access
// deopts in the bounds check rather than going through feedback that already
// handles out-of-bounds accesses. The comment keeps the compilation cache
// from sharing one function, and its feedback, between calls.
let count = 0;
function maglev(body, ...args) {
  const fn = new Function('a', 'i', 'v', `${body} // ${count++}`);
  %PrepareFunctionForOptimization(fn);
  fn(...args);
  fn(...args);
  %OptimizeMaglevOnNextCall(fn);
  fn(...args);
  assertTrue(isMaglevved(fn));
  return fn;
}

function check(ta) {
  const n = ta.length;
  ta[0] = 7;
  ta[1] = 3;
  ta[n - 1] = 9;

  for (const i of [-1, -2, INT32_MIN, n, INT32_MAX]) {
    assertEquals(undefined, maglev('return a[i];', ta, 0)(ta, i));
    maglev('a[i] = v;', ta, 1, 3)(ta, i, 5);
  }
  for (const i of [-1, -4, INT32_MIN, 4 * n, INT32_MAX]) {
    assertEquals(undefined, maglev('return a[i >> 2];', ta, 4)(ta, i));
  }
  assertEquals(7, maglev('return a[i];', ta, 1)(ta, 0));
  assertEquals(9, maglev('return a[i];', ta, 0)(ta, n - 1));
  assertEquals(7, ta[0]);
  assertEquals(3, ta[1]);
  assertEquals(9, ta[n - 1]);
}

check(new Int32Array(16));

const dv = new DataView(new ArrayBuffer(16));
for (const i of [-1, INT32_MIN, 15]) {
  const fn = maglev('return a.getInt16(i, true);', dv, 2);
  assertThrows(() => fn(dv, i), RangeError);
}
assertEquals(0, maglev('return a.getInt16(i, true);', dv, 2)(dv, 14));

// With more than 2**32 elements, a negative index read as an unsigned 32-bit
// number would be in bounds. The mock allocator backs only the first page.
if (%Is64Bit()) {
  const big = new Uint8Array(2 ** 32 + 8);
  big[0] = 7;
  for (const i of [-1, INT32_MIN]) {
    assertEquals(undefined, maglev('return a[i];', big, 0)(big, i));
    assertEquals(undefined, maglev('return a[i >> 2];', big, 0)(big, i));
    maglev('a[i] = v;', big, 0, 7)(big, i, 5);
  }
  assertEquals(7, big[0]);
}

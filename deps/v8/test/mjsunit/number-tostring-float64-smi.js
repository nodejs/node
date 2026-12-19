// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Verify that Float64ToString canonicalizes Smi-valued doubles (matching
// NumberToString) so they hit the preallocated number string table and
// SmiStringCache instead of DoubleStringCache, while still handling -0.0,
// Smi/int32 boundaries, non-integers, and special values.

function f64ToString(arr, i) {
  return '' + arr[i];
}

const warm = new Float64Array([1.5, 2.5]);
%PrepareFunctionForOptimization(f64ToString);
assertEquals('1.5', f64ToString(warm, 0));
assertEquals('2.5', f64ToString(warm, 1));
%OptimizeFunctionOnNextCall(f64ToString);

// Small non-negative Smi-valued doubles return the read-only preallocated
// internalized strings (even on the runtime slow path or under GC stress).
const small = new Float64Array([0, -0.0, 1, 42, 99]);
assertTrue(%IsSameHeapObject('0', f64ToString(small, 0)));
assertTrue(%IsSameHeapObject('0', f64ToString(small, 1)));
assertTrue(%IsSameHeapObject('1', f64ToString(small, 2)));
assertTrue(%IsSameHeapObject('42', f64ToString(small, 3)));
assertTrue(%IsSameHeapObject('99', f64ToString(small, 4)));

// Exercise SmiStringCache initial-to-full growth via colliding Smi-valued
// doubles routed through Runtime_Float64ToStringSlow.
const colliding = new Float64Array(512);
for (let i = 0; i < colliding.length; i++) colliding[i] = 1000 + i * 256;
const out = new Array(colliding.length);
for (let i = 0; i < colliding.length; i++) out[i] = f64ToString(colliding, i);
for (let i = 0; i < colliding.length; i++) {
  assertEquals(String(1000 + i * 256), out[i]);
  assertEquals(out[i], f64ToString(colliding, i));
}

const cases = [
  [0, '0'],
  [-0.0, '0'],
  [-1, '-1'],
  [100, '100'],
  [42373, '42373'],
  [-1073741824, '-1073741824'],  // 31-bit Smi::kMinValue
  [-1073741825, '-1073741825'],
  [1073741823, '1073741823'],    // 31-bit Smi::kMaxValue
  [1073741824, '1073741824'],
  [-2147483648, '-2147483648'],  // INT32_MIN
  [-2147483649, '-2147483649'],
  [2147483647, '2147483647'],    // INT32_MAX
  [2147483648, '2147483648'],
  [9007199254740992, '9007199254740992'],
  [-9007199254740992, '-9007199254740992'],
  [42373.25, '42373.25'],
  [NaN, 'NaN'],
  [Infinity, 'Infinity'],
  [-Infinity, '-Infinity'],
];
const vals = new Float64Array(cases.map(c => c[0]));
for (let r = 0; r < 2; r++) {
  for (let i = 0; i < cases.length; i++) {
    assertEquals(cases[i][1], f64ToString(vals, i));
  }
}

// Array.prototype.join on PACKED_DOUBLE_ELEMENTS and HOLEY_DOUBLE_ELEMENTS.
const single = [1.5];
single[0] = 42;
assertTrue(%HasDoubleElements(single));
assertTrue(%IsSameHeapObject('42', single.join(',')));
const packed = [1.5];
for (const [v] of cases) packed.push(v);
assertTrue(%HasDoubleElements(packed));
assertEquals(['1.5', ...cases.map(c => c[1])].join(','), packed.join(','));
const holey = [1.5, , -0.0, 42, 42373, , -1073741824, 1073741824, NaN];
assertTrue(%HasDoubleElements(holey));
assertEquals('1.5,,0,42,42373,,-1073741824,1073741824,NaN', holey.join(','));

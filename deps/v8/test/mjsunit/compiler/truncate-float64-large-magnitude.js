// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbofan

// Doubles outside [-2^62, 2^62) do not take the inline int64 conversion that
// arm64 uses without FEAT_JSCVT.

const values = new Float64Array([
  2 ** 62 - 512, 2 ** 62, 2 ** 62 + 1024, 2 ** 63 - 1024, 2 ** 63,
  2 ** 64 + 4096, -(2 ** 62) + 512, -(2 ** 62), -(2 ** 62) - 1024,
  -(2 ** 62) - 2048, -(2 ** 63), -(2 ** 63) - 4096, 1e300, -1e300, Infinity,
  -Infinity, NaN
]);
const expected = [
  -512, 0, 1024, -1024, 0, 4096, 512, 0, -1024, -2048, 0, -4096, 0, 0, 0, 0, 0
];

function truncate(array, i) {
  return array[i] | 0;
}

%PrepareFunctionForOptimization(truncate);
assertEquals(-512, truncate(values, 0));
%OptimizeFunctionOnNextCall(truncate);
for (let i = 0; i < values.length; i++) {
  assertEquals(expected[i], truncate(values, i));
}
assertOptimized(truncate);

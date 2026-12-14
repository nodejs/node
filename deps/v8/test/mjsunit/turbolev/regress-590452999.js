// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc --turbolev --turbofan

let sink;

function foo(a, b, n, mode) {
  // StringOrOddball feedback: lowered to StringOrOddballStrictEqual, which
  // starts with TaggedEqual(a, b).
  let r1 = a === b;
  // The only use of r1 is removed by Turboshaft loop unrolling, after
  // TaggedEqual(a, b) has been GVN'd with the one below.
  for (let k = 0; k < 2; k++) {
    if (k == 2) sink = r1;
  }
  // Shortcuts the ThinString `a` to `b`.
  gc();
  let r2 = false;
  if (mode) {
    do {
      // String feedback: lowered to StringEqual, which starts with
      // TaggedEqual(a, b). It must not reuse the result from before the GC.
      r2 = a === b;
      // Keeps `a === b` in the loop header, where TaggedEqual(a, b) is not
      // recomputed.
      for (let j = 0; j < n; j++) {}
    } while (--n > 0);
  }
  return r2;
}
%PrepareFunctionForOptimization(foo);

const b = 'abcdefghijklmnopq';
assertFalse(foo(undefined, b, 1, false));
assertFalse(foo('x'.repeat(17), b, 1, true));
%OptimizeFunctionOnNextCall(foo);
const a = %ConstructThinString('abcdefghijklmnop'.concat('q'));
assertTrue(foo(a, b, 1, true));
assertOptimized(foo);

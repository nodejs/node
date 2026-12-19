// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc --turbofan

let sink;

function foo(a, b, o, n, mode) {
  // StringOrOddball feedback: lowered to StringOrOddballStrictEqual, which
  // starts with TaggedEqual(a, b).
  let r1 = a === b;
  // `o.p` is folded to 0 late in Turboshaft, so the only use of r1 goes away
  // after TaggedEqual(a, b) has been GVN'd with the one below.
  o.p = 0;
  if (o.p) sink = r1;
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
const o = {p: 0};
assertFalse(foo(undefined, b, o, 1, false));
assertFalse(foo('x'.repeat(17), b, o, 1, true));
%OptimizeFunctionOnNextCall(foo);
const a = %ConstructThinString('abcdefghijklmnop'.concat('q'));
assertTrue(foo(a, b, o, 1, true));
assertOptimized(foo);

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --verify-simplified-lowering

(function TestTruncatedDiv() {
  function inner(c, y, a, b) {
    const v = (c ? 1 : 0) ? 's' : 2;
    const z = c ? 0 : 1;
    if (y + 1 === 0) return 0;
    const d = (v / z) | 0;
    let res = true;
    if (a) {
      const safe = Number.isSafeInteger(d);
      res = b ? safe : !safe;
    }
    return res ? 1 : 0;
  }

  function foo(y, a, b) {
    return inner(true, y, a, b);
  }

  %PrepareFunctionForOptimization(inner);
  %PrepareFunctionForOptimization(foo);
  inner(false, 1, true, true);
  inner(false, 1, true, false);
  inner(false, -1, false, false);
  foo(-1, false, false);
  %OptimizeFunctionOnNextCall(foo);
  assertEquals(0, foo(-1, false, false));
  assertEquals(1, foo(1, true, true));
  assertEquals(0, foo(1, true, false));
})();

(function TestTruncatedMod() {
  function inner(c, y, a, b) {
    const v = (c ? 1 : 0) ? 's' : 2;
    const z = c ? 0 : 1;
    if (y + 1 === 0) return 0;
    const d = (v % z) | 0;
    let res = true;
    if (a) {
      const safe = Number.isSafeInteger(d);
      res = b ? safe : !safe;
    }
    return res ? 1 : 0;
  }

  function foo(y, a, b) {
    return inner(true, y, a, b);
  }

  %PrepareFunctionForOptimization(inner);
  %PrepareFunctionForOptimization(foo);
  inner(false, 1, true, true);
  inner(false, 1, true, false);
  inner(false, -1, false, false);
  foo(-1, false, false);
  %OptimizeFunctionOnNextCall(foo);
  assertEquals(0, foo(-1, false, false));
  assertEquals(1, foo(1, true, true));
  assertEquals(0, foo(1, true, false));
})();

(function TestTruncatedModByOne() {
  function inner(c, y, a, b) {
    const v = (c ? 1 : 0) ? 's' : 2;
    if (y + 1 === 0) return 0;
    const d = (v % 1) | 0;
    let res = true;
    if (a) {
      const safe = Number.isSafeInteger(d);
      res = b ? safe : !safe;
    }
    return res ? 1 : 0;
  }

  function foo(y, a, b) {
    return inner(true, y, a, b);
  }

  %PrepareFunctionForOptimization(inner);
  %PrepareFunctionForOptimization(foo);
  inner(false, 1, true, true);
  inner(false, 1, true, false);
  inner(false, -1, false, false);
  foo(-1, false, false);
  %OptimizeFunctionOnNextCall(foo);
  assertEquals(0, foo(-1, false, false));
  assertEquals(1, foo(1, true, true));
  assertEquals(0, foo(1, true, false));
})();

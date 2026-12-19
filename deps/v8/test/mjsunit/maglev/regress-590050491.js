// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

(function testSmiPhi() {
  function foo(n) {
    let acc = 0;
    let x = 0;
    for (let outer = 0; outer < 2; outer++) {
      for (let inner = 0; inner < n; inner++) {
        for (let k = 0; k < 0; k++) {}
        try {
          x = x + 1;
          undeclared_global;
        } catch (e) {}
      }
      acc = acc + x;
    }
    return acc;
  }

  %PrepareFunctionForOptimization(foo);
  assertEquals(3, foo(1));
  assertEquals(0, foo(0));
  %OptimizeFunctionOnNextCall(foo);
  assertEquals(0, foo(0));
})();

(function testHoleyFloat64Phi() {
  Number.prototype.tagProp = 1;
  const src = [1.5, , 2.5];
  const dst = [1.5, , 2.5];

  function bar(n) {
    let x = src[0];
    x.tagProp;
    for (let outer = 0; outer < 2; outer++) {
      dst[0] = x;
      for (let inner = 0; inner < n; inner++) {
        for (let k = 0; k < 0; k++) {}
        try {
          x = src[0];
          undeclared_global;
        } catch (e) {}
      }
      x.tagProp;
    }
  }

  %PrepareFunctionForOptimization(bar);
  bar(1);
  bar(0);
  %OptimizeFunctionOnNextCall(bar);
  bar(0);
})();

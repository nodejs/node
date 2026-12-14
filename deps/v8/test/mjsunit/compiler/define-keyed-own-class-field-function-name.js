// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

(function TestComputedStringFieldFunctionName() {
  const k = 'myProp';
  class C {
    [k] = () => {};
  }

  %PrepareFunctionForOptimization(C);
  for (let i = 0; i < 20; i++) {
    assertEquals('myProp', (new C()).myProp.name);
  }
  %OptimizeFunctionOnNextCall(C);
  assertEquals('myProp', (new C()).myProp.name);
})();

(function TestComputedSymbolFieldFunctionName() {
  const sym = Symbol('symDesc');
  const emptySym = Symbol();
  class C {
    [sym] = function() {};
    [emptySym] = () => {};
  }

  %PrepareFunctionForOptimization(C);
  for (let i = 0; i < 20; i++) {
    const c = new C();
    assertEquals('[symDesc]', c[sym].name);
    assertEquals('', c[emptySym].name);
  }
  %OptimizeFunctionOnNextCall(C);
  const c = new C();
  assertEquals('[symDesc]', c[sym].name);
  assertEquals('', c[emptySym].name);
})();

(function TestComputedElementFieldFunctionName() {
  const idx = 0;
  class C {
    [idx] = () => {};
  }

  %PrepareFunctionForOptimization(C);
  for (let i = 0; i < 20; i++) {
    assertEquals('0', (new C())[0].name);
  }
  %OptimizeFunctionOnNextCall(C);
  assertEquals('0', (new C())[0].name);
})();

(function TestComputedFieldNamedFunctionPreserved() {
  const k = 'myProp';
  class C {
    [k] = function explicitName() {};
  }

  %PrepareFunctionForOptimization(C);
  for (let i = 0; i < 20; i++) {
    assertEquals('explicitName', (new C()).myProp.name);
  }
  %OptimizeFunctionOnNextCall(C);
  assertEquals('explicitName', (new C()).myProp.name);
})();

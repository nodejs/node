// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis
// Flags: --maglev-verify-dominance --turbofan

function nop() {}
%NeverOptimizeFunction(nop);

function foo() {
  const obj = { x: 1, y: 3 };
  for (let i = 0; i < 2; i++) {
    let saved = obj.x;
    for (let j = 0; j < 2; j++) {
      // Prevent Maglev KNA from folding `obj.x` before escape analysis.
      nop();
      obj.y = obj.x;
      obj.x = saved;
    }
    obj.x = 2;
  }
  %AssertEscapeAnalysisElided(obj);
  return obj.x + obj.y;
}

%PrepareFunctionForOptimization(foo);
assertEquals(4, foo());
assertEquals(4, foo());

%OptimizeFunctionOnNextCall(foo);
assertEquals(4, foo());
assertOptimized(foo);

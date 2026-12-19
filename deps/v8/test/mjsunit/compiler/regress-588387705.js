// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --no-use-ic

let v0 = 0;
v0++;
function f2() {
  let last;
  for (let v3 = 0; v3 < 5; v3++) {
    const v7 = (v3 && v0) << 1;
    const v8 = { exploredValue: v7 };
    function f9() {}
    last = v8;
  }
  return last.exploredValue;
}
%PrepareFunctionForOptimization(f2);
assertEquals(2, f2());
%OptimizeFunctionOnNextCall(f2);
assertEquals(2, f2());

// Also verify non-zero positive and negative Smi constants bitcast to Word32
// in a FrameState (e.g. via `x << 1` on a Smi-valued NumberConstant).
function testPos() {
  let first;
  for (let i = 5; i < 7; i++) {
    const shifted = (i || v0) << 1;
    const obj = { exploredValue: shifted };
    function inner() {}
    if (first === undefined) first = obj.exploredValue;
  }
  return first;
}
%PrepareFunctionForOptimization(testPos);
assertEquals(10, testPos());
%OptimizeFunctionOnNextCall(testPos);
assertEquals(10, testPos());

function testNeg() {
  let first;
  for (let i = -3; i < 0; i++) {
    const shifted = (i || v0) << 1;
    const obj = { exploredValue: shifted };
    function inner() {}
    if (first === undefined) first = obj.exploredValue;
  }
  return first;
}
%PrepareFunctionForOptimization(testNeg);
assertEquals(-6, testNeg());
%OptimizeFunctionOnNextCall(testNeg);
assertEquals(-6, testNeg());

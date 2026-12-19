// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// A Float64 phi whose only compiled use truncates, kept alive solely by the
// caller frame that is the parent of the deopt frames inside an inlined
// callee. The catch handler was never used, so a throw lazy-deopts through the
// callee's frame chain and the interpreter then reads `p` untruncated.
function thrower(o) {
  o.check;         // eager deopt point inside the callee
  return o.foo();  // lazy deopt point inside the callee
}
function f(c, x, y, o) {
  let p = c ? x + 0.5 : y + 1.5;
  try {
    thrower(o);
  } catch (e) {
    return p;  // only reachable through the lazy deopt
  }
  return p | 0;
}
const ok = {check: 1, foo() { return 1; }};
const bad = {check: 1, foo() { throw 1; }};
%PrepareFunctionForOptimization(thrower);
%PrepareFunctionForOptimization(f);
assertEquals(1, f(true, 1, 2, ok));
assertEquals(3, f(false, 1, 2, ok));
%OptimizeFunctionOnNextCall(f);
assertEquals(1, f(true, 1, 2, ok));
assertEquals(1.5, f(true, 1, 2, bad));

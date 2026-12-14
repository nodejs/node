// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

function g(v) {
  Math.min(v);
}

function h(v) {
  return v + 2.5;
}

function f(c, x, y) {
  let p = c ? x + 0.5 : y + 1.5;
  g(p);
  let r = h(p);
  return (p | 0) + r;
}

%PrepareFunctionForOptimization(g);
%PrepareFunctionForOptimization(h);
%PrepareFunctionForOptimization(f);
%DisableEagerInlining(g);
%DisableEagerInlining(h);
assertEquals(5, f(true, 1, 2));
assertEquals(9, f(false, 1, 2));
%OptimizeFunctionOnNextCall(f);
assertEquals(5, f(true, 1, 2));
assertEquals(9, f(false, 1, 2));

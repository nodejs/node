// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// Storing to a context slot through an aliasing context (e.g.
// LoadTaggedField(closure, context)) inside a non-peeled inner loop must set
// LoopEffects::may_have_aliasing_contexts even when the inner loop's KNA has
// no cached context slots to clear, so enclosing loops do not treat pre-loop
// loads from the aliased CreateFunctionContext as loop-invariant.

function sideEffect() {}
%NeverOptimizeFunction(sideEffect);

function f(n, holder) {
  let x = 0;
  holder.fn = function setX(v) {
    x = v;
  };
  sideEffect();
  let a = x;
  for (let i = 0; i < n; i++) {
    for (let j = 0; j < 2; j++) {
      holder.fn(j + 1);
    }
    a += x;
  }
  return [a, x];
}

const holder = {fn: null};
%PrepareFunctionForOptimization(f);
for (let k = 0; k < 20; k++) {
  assertEquals([4, 2], f(2, holder));
}
%OptimizeFunctionOnNextCall(f);
assertEquals([4, 2], f(2, holder));
assertEquals([0, 0], f(0, holder));

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev
// Flags: --turbolev-non-eager-inlining --turbolev-non-eager-loop-peeling

function thrower(flag) {
  if (flag) return {x: 0};
  throw 1;
}
%PrepareFunctionForOptimization(thrower);
%DisableEagerInlining(thrower);

function idPhi(x, c) {
  return c ? x : thrower(false);
}
%PrepareFunctionForOptimization(idPhi);
%DisableEagerInlining(idPhi);

function getIdPhi() {
  return idPhi;
}
%PrepareFunctionForOptimization(getIdPhi);
%DisableEagerInlining(getIdPhi);

function f(state, pre, trigger, alt, c) {
  let held;
  // No loop-header phis: loop state lives on `state`.
  for (;;) {
    %AssertPeeled();
    const g = alt === null ? getIdPhi() : alt;
    held = g(pre, c);
    if (state.stop === 1) break;
    state.i++;
    if (state.i > 2) break;
  }
  if (trigger) return held.x;
}

function outer(state, pre, trigger, c) {
  state.stop = 1;
  return f(state, pre, trigger, null, c);
}

%PrepareFunctionForOptimization(f);
%PrepareFunctionForOptimization(outer);

const pre = {x: 10};
thrower(true);
idPhi(pre, true);
assertThrows(() => idPhi(pre, false));
getIdPhi();

for (const alt of [x => x, x => x, x => x, x => x, x => x]) {
  f({i: 0, stop: 0}, pre, false, alt, true);
}
f({i: 0, stop: 1}, pre, false, x => x, true);
outer({i: 0, stop: 1}, pre, false, true);

%OptimizeFunctionOnNextCall(outer);
assertEquals(undefined, outer({i: 0, stop: 1}, pre, false, true));
assertEquals(10, outer({i: 0, stop: 1}, pre, true, true));

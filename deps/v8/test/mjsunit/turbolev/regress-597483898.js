// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev
// Flags: --turbolev-non-eager-inlining --turbolev-non-eager-loop-peeling

function id(x) {
  return x;
}
%PrepareFunctionForOptimization(id);
%DisableEagerInlining(id);

function getId() {
  return id;
}
%PrepareFunctionForOptimization(getId);
%DisableEagerInlining(getId);

function f(n, trigger, alt) {
  let acc = {x: 10};
  let held;
  for (let i = 0;; i++) {
    %AssertPeeled();
    const g = alt === null ? getId() : alt;
    held = g(acc);
    if (i >= n) break;
    acc = {x: i + 1};
  }
  if (trigger) return held.x;
}

function outer(n, trigger) {
  return f(n, trigger, null);
}

%PrepareFunctionForOptimization(f);
%PrepareFunctionForOptimization(outer);
for (const alt of [x => x, x => x, x => x, x => x, x => x]) {
  f(2, false, alt);
}
id({x: 0});
getId();
outer(2, false);

%OptimizeFunctionOnNextCall(outer);
assertEquals(undefined, outer(0, false));
assertEquals(10, outer(0, true));
assertEquals(2, outer(2, true));

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis
// Flags: --no-maglev-range-analysis --no-turbolev-untagged-phis

function id(x) { return x; }
%PrepareFunctionForOptimization(id);
%DisableEagerInlining(id);

function getFn() { return id; }
%PrepareFunctionForOptimization(getFn);
%DisableEagerInlining(getFn);

function inner(k, zk, flag, arr) {
  let obj = {};
  let i = id(k);
  let z = id(zk);
  getFn();
  let idx = (i > 5 ? "a" : i - 1 - z) | 0;
  if (flag) arr[idx] = 0;
}
%PrepareFunctionForOptimization(inner);

function outer(flag, arr) {
  inner(0, 0, flag, arr);
}

%PrepareFunctionForOptimization(outer);
outer(false, [1]);
inner(1, 0.5, true, [1]);

%OptimizeFunctionOnNextCall(outer);
outer(false, [1]);
assertOptimized(outer);

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Cross-branch allocation folding with differing branch sizes, post-merge
// coalesced allocations, and elided write barriers across branches.
function foldAcrossBranches(cond, value) {
  let first = {x: 1, y: 2};
  let second = {x: 3, y: 4};
  let branch_obj;
  if (cond) {
    branch_obj = {p: value, q: 1, r: 2, s: 3};
    first.x = branch_obj;
  } else {
    branch_obj = {p: value};
    second.x = branch_obj;
  }
  return [first, second, branch_obj];
}

%PrepareFunctionForOptimization(foldAcrossBranches);
for (let i = 0; i < 10; i++) {
  foldAcrossBranches(true, {v: i});
  foldAcrossBranches(false, {v: i});
}
%OptimizeFunctionOnNextCall(foldAcrossBranches);

// Run enough iterations to trigger AllocateSlow and top-rewind on both paths.
for (let i = 0; i < 2000; i++) {
  let payload = {v: i};
  let res_true = foldAcrossBranches(true, payload);
  assertEquals(res_true[0].x, res_true[2]);
  assertEquals(res_true[2].p, payload);
  assertEquals(res_true[2].s, 3);

  let res_false = foldAcrossBranches(false, payload);
  assertEquals(res_false[1].x, res_false[2]);
  assertEquals(res_false[2].p, payload);
  assertEquals(res_false[0].y, 2);
}

// Allocation folding across an eager deopt check: deopting between the
// reserving head and the folded allocation must leave the LAB iterable.
function foldAcrossEagerDeopt(smi_val, value) {
  let before = {a: 1, b: 2};
  // Forces an eager-deopting Smi check between the two allocations.
  let doubled = (smi_val | 0) + smi_val;
  let after = {c: doubled, d: value};
  before.a = after;
  return [before, after];
}

%PrepareFunctionForOptimization(foldAcrossEagerDeopt);
for (let i = 0; i < 10; i++) {
  foldAcrossEagerDeopt(i, {k: i});
}
%OptimizeFunctionOnNextCall(foldAcrossEagerDeopt);

for (let i = 0; i < 500; i++) {
  let res = foldAcrossEagerDeopt(i, {k: i});
  assertEquals(res[0].a, res[1]);
  assertEquals(res[1].c, i * 2);
}

// Trigger eager deopt mid-reservation; --verify-heap verifies LAB iterability.
let deopt_res = foldAcrossEagerDeopt(1.5, {k: 42});
assertEquals(deopt_res[0].a, deopt_res[1]);
assertEquals(deopt_res[1].c, 2.5);
assertEquals(deopt_res[1].d.k, 42);

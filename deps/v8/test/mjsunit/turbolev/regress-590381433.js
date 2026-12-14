// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev-future

function TaggedBox(v) {
  this.prop = v;
}
new TaggedBox(1);
new TaggedBox("hello");
const tb_trans = new TaggedBox(1);
tb_trans.extra = 1;

function SmiBox(v) {
  this.prop = v;
}
const smi_box = new SmiBox(1);
smi_box.prop = 2;

const p0 = Promise.resolve(1);
const h_arr = [1.5, , 2.5];
let skip = false;

function inner(f2, z, p, obj_tagged, other_tagged, limit) {
  if (skip) return 0;
  let u = 0;
  for (let j = 0; j < limit; j++) {
    obj_tagged.prop = f2;
    other_tagged.extra = 1;
    const o = j === 0 ? obj_tagged : smi_box;
    if (limit === 2 && j === 0) continue;
    const v = o.prop;
    u = v | z;
  }
  let y = u;
  let sum = 0;
  for (let k = 0; k < 2; k++) {
    sum = (sum + y) | 0;
    y = u;
  }
  return p.then(y);
}

function foo(n, p, obj_tagged, other_tagged) {
  const x = (n & 3) < 10 ? undefined : 1;
  const z = (n & 3) < 10 ? 0 : 1;

  let f2 = undefined;
  for (let m = 0; m < 2; m++) {
    h_arr[1] = f2;
    f2 = m === 0 ? undefined : x;
  }
  return inner(f2, z, p, obj_tagged, other_tagged, 1);
}

%PrepareFunctionForOptimization(inner);
%PrepareFunctionForOptimization(foo);

skip = false;
for (let i = 0; i < 5; i++) {
  inner(1, 0, p0, new TaggedBox(1), new TaggedBox(1), 2);
}

skip = true;
const tb1 = new TaggedBox(1);
const tb2 = new TaggedBox(1);
for (let i = 0; i < 5; i++) {
  assertEquals(0, foo(i, p0, tb1, tb2));
}

%OptimizeFunctionOnNextCall(foo);
assertEquals(0, foo(0, p0, tb1, tb2));

// Verify the eager map check deopt on the !skip path still executes cleanly.
skip = false;
assertTrue(foo(0, p0, new TaggedBox(1), new TaggedBox(1)) instanceof Promise);

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev-future

// Make initial_array_iterator_map unstable so a call clears its cached map
// while keeping the iterator as an InlinedAllocation.
[].values().extra = 1;

function SmiBox(v) {
  this.prop = v;
}
const smi_box = new SmiBox(1);
smi_box.prop = 2;

function nop() {}
%NeverOptimizeFunction(nop);

function dummy_fn() {
  return 0;
}

const p0 = Promise.resolve(1);
const h_arr = [1.5, , 2.5];
const dv = new DataView(new ArrayBuffer(8));
let skip_inner = false;
let skip_helper = false;

function helper(o, z, p) {
  if (skip_helper) return 0;
  nop();
  const v = o.prop;
  const u = v | z;
  let y = u;
  let sum = 0;
  for (let k = 0; k < 2; k++) {
    sum = (sum + y) | 0;
    y = u;
  }
  return p.then(y);
}

function get_helper(a, d) {
  let s = 0;
  for (let i = 0; i < a; i++) {
    s = (s + i) | 0;
  }
  if (d) return dummy_fn;
  return helper;
}

function inner(f2, z, p, d) {
  if (skip_inner) return 0;
  DataView.prototype.getInt8.call(f2, 0);
  const iter = Array.prototype.values.call(f2);
  const fn = get_helper(1, d);
  return fn(iter, z, p);
}

function foo(n, p) {
  const x = (n & 3) < 10 ? undefined : 1;
  const z = (n & 3) < 10 ? 0 : 1;
  let f2 = (n & 3) < 10 ? undefined : dv;
  for (let m = 0; m < 2; m++) {
    if (m > 0) h_arr[1] = f2;
    f2 = m === 0 ? undefined : x;
  }
  return inner(f2, z, p, false);
}

%PrepareFunctionForOptimization(helper);
%PrepareFunctionForOptimization(get_helper);
%PrepareFunctionForOptimization(inner);
%PrepareFunctionForOptimization(foo);

helper(smi_box, 0, p0);
get_helper(2, false);
get_helper(2, true);

skip_helper = true;
for (let i = 0; i < 5; i++) {
  inner(dv, 0, p0, false);
  inner(dv, 0, p0, true);
}

skip_inner = true;
skip_helper = false;
assertEquals(0, foo(0, p0));

%OptimizeFunctionOnNextCall(foo);
assertEquals(0, foo(0, p0));

// Verify the eager CheckInstanceType deopt on the !skip_inner path throws.
skip_inner = false;
assertThrows(() => foo(0, p0), TypeError);

// Variant exercising the stable_field_map folded branch: AssumeMap emission
// and KNA recomputation when the folded iterated_object has unknown maps.
(function testStableFieldMapAssumeMap() {
  function ObjBox(v) {
    this.prop = v;
  }
  const box1 = new ObjBox({a: 1});
  const box2 = new ObjBox({a: 2});
  let skip_i = false;
  let skip_h = false;

  function h(o) {
    if (skip_h) return 0;
    nop();
    const v = o.prop;
    return v.a;
  }
  function get_h(a, d) {
    let s = 0;
    for (let i = 0; i < a; i++) s = (s + i) | 0;
    return d ? dummy_fn : h;
  }
  function i_fn(x, d) {
    if (skip_i) return 0;
    DataView.prototype.getInt8.call(x, 0);
    const iter = Array.prototype.values.call(x);
    return get_h(1, d)(iter);
  }
  function f(x) {
    return i_fn(x, false);
  }

  %PrepareFunctionForOptimization(h);
  %PrepareFunctionForOptimization(get_h);
  %PrepareFunctionForOptimization(i_fn);
  %PrepareFunctionForOptimization(f);

  assertEquals(1, h(box1));
  assertEquals(2, h(box2));
  get_h(2, false);
  get_h(2, true);

  skip_h = true;
  for (let i = 0; i < 5; i++) {
    assertEquals(0, i_fn(dv, false));
    assertEquals(0, i_fn(dv, true));
  }

  skip_i = true;
  skip_h = false;
  assertEquals(0, f(undefined));

  %OptimizeFunctionOnNextCall(f);
  assertEquals(0, f(undefined));

  skip_i = false;
  assertThrows(() => f(undefined), TypeError);
})();

// Variant exercising KnownMapsMerger contradiction abort when the folded
// iterated_object has a disjoint non-stale stable map.
(function testStableFieldMapContradiction() {
  function Target() {
    this.a = 1;
    this.b = 2;
    this.c = 3;
    this.d = 4;
  }
  function Wrong() {
    this.x = 1;
  }
  function ObjBox(v) {
    this.prop = v;
  }
  for (let i = 0; i < 20; i++) {
    new Target();
    new Wrong();
    new ObjBox(new Target());
  }
  const box = new ObjBox(new Target());
  box.prop = new Target();
  let skip = false;

  function h(o) {
    if (skip) return 0;
    nop();
    const b = o.prop;
    return b.d;
  }
  function f() {
    const w = new Wrong();
    const iter = Array.prototype.values.call(w);
    return h(iter);
  }

  %PrepareFunctionForOptimization(Target);
  %PrepareFunctionForOptimization(Wrong);
  %PrepareFunctionForOptimization(h);
  %PrepareFunctionForOptimization(f);

  for (let i = 0; i < 5; i++) assertEquals(4, h(box));
  skip = true;
  for (let i = 0; i < 5; i++) assertEquals(0, f());

  %OptimizeFunctionOnNextCall(f);
  assertEquals(0, f());

  skip = false;
  assertThrows(() => f(), TypeError);
})();

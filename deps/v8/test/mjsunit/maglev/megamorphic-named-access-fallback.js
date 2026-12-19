// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

function loadName(x) {
  return x.name;
}

function storeProto(x, v) {
  x.prototype = v;
}

function storeProp(x, v) {
  x.prop = v;
}

function hasProp(x) {
  return "prop" in x;
}

function targetFn() {}
const boundFn = targetFn.bind(null);
const protoA = {};
const protoB = {};

function callConstantMegamorphicLoad() {
  return loadName(boundFn);
}

// Hits the IsJSFunctionWithPrototype non-load bailout in TryBuildNamedAccess.
function callConstantFnStoreProto(v) {
  storeProto(targetFn, v);
  return targetFn.prototype;
}

// Fast-mode object with a Proxy prototype: reading the own field `known`
// records a fresh map in KNA, and accessing `prop` walks into the Proxy
// prototype so PropertyAccessInfo bails out to the megamorphic IC.
const proxyTarget = { prop: 1 };
const proxyProto = new Proxy(proxyTarget, {
  get(t, k) { return t[k]; },
  set(t, k, v) { t[k] = v; return true; },
  has(t, k) { return k in t; },
});
const proxyChild = Object.create(proxyProto);
Object.defineProperty(proxyChild, "known", {
  value: 0,
  writable: true,
  enumerable: true,
  configurable: true,
});

function callInferredMegamorphicStore(x, v) {
  void x.known;
  storeProp(x, v);
  return proxyTarget.prop;
}

function callInferredMegamorphicHas(x) {
  void x.known;
  return hasProp(x);
}

class Base {
  get val() { return this.x; }
}
class Derived extends Base {
  constructor(x) { super(); this.x = x; }
  get val() { return -1; }
  readSuper() { return super.val; }
}

%PrepareFunctionForOptimization(loadName);
%PrepareFunctionForOptimization(storeProto);
%PrepareFunctionForOptimization(storeProp);
%PrepareFunctionForOptimization(hasProp);
%PrepareFunctionForOptimization(callConstantMegamorphicLoad);
%PrepareFunctionForOptimization(callConstantFnStoreProto);
%PrepareFunctionForOptimization(callInferredMegamorphicStore);
%PrepareFunctionForOptimization(callInferredMegamorphicHas);
%PrepareFunctionForOptimization(Derived.prototype.readSuper);

for (let i = 0; i < 10; i++) {
  let o = {};
  o["p" + i] = i;
  o.name = "n" + i;
  o.prototype = i;
  loadName(o);
  storeProto(o, i);
  storeProp(o, i);
  hasProp(o);
}

// Warm `super.val` across distinct prototype maps so its IC becomes
// megamorphic, then install a Proxy prototype to also bail out if the lookup
// start object is folded to a constant (exercising the
// `receiver != lookup_start_object` guard).
const dWarm = new Derived(7);
for (let i = 0; i < 10; i++) {
  let p = {};
  p["p" + i] = i;
  Object.defineProperty(p, "val", { get() { return this.x; } });
  Object.setPrototypeOf(Derived.prototype, p);
  assertEquals(7, dWarm.readSuper());
}
const superProxy = new Proxy({}, {
  get(t, k, receiver) { return k === "val" ? receiver.x : undefined; },
});
Object.setPrototypeOf(Derived.prototype, superProxy);

assertEquals("bound targetFn", callConstantMegamorphicLoad());
assertSame(protoA, callConstantFnStoreProto(protoA));
assertEquals(42, callInferredMegamorphicStore(proxyChild, 42));
assertEquals(true, callInferredMegamorphicHas(proxyChild));
delete proxyTarget.prop;
assertEquals(false, callInferredMegamorphicHas(proxyChild));
assertEquals(7, dWarm.readSuper());

%OptimizeFunctionOnNextCall(callConstantMegamorphicLoad);
%OptimizeFunctionOnNextCall(callConstantFnStoreProto);
%OptimizeFunctionOnNextCall(callInferredMegamorphicStore);
%OptimizeFunctionOnNextCall(callInferredMegamorphicHas);
%OptimizeFunctionOnNextCall(Derived.prototype.readSuper);

assertEquals("bound targetFn", callConstantMegamorphicLoad());
assertSame(protoB, callConstantFnStoreProto(protoB));
assertEquals(99, callInferredMegamorphicStore(proxyChild, 99));
assertEquals(true, callInferredMegamorphicHas(proxyChild));
delete proxyTarget.prop;
assertEquals(false, callInferredMegamorphicHas(proxyChild));
assertEquals(11, new Derived(11).readSuper());

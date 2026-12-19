// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev-non-eager-inlining

// Make initial JSArrayIterator map unstable.
([].keys()).x = 1;

let target_obj = {prop: 1};
let handler_obj = {
  get(target, prop, receiver) {
    return 42;
  }
};
let g_proxy = new Proxy(target_obj, handler_obj);
let s_wrap = new String('abc');

function makeProtoObj(proto) {
  let o = Object.create(proto);
  o.dbl = 1.5;
  return o;
}
let h1 = makeProtoObj({a: 1});
let h2 = makeProtoObj({b: 2});
let h3 = makeProtoObj({c: 3});
let h4 = makeProtoObj({d: 4});
let h5 = makeProtoObj({e: 5});

var g_const_handler = handler_obj;
var g_const_wrap = s_wrap;
var g_const_homo = h1;

function getUntagged(a) {
  return a + 1;
}
%DisableEagerInlining(getUntagged);

function sideEffect() {}
%NeverOptimizeFunction(sideEffect);

function loadProxy(p, a) {
  return p.prop + a;
}
%DisableEagerInlining(loadProxy);

function loadWrapperLength(p, a) {
  return p.length + a;
}
%DisableEagerInlining(loadWrapperLength);

function loadHomomorphicDouble(p, a) {
  return p.dbl + a;
}
%DisableEagerInlining(loadHomomorphicDouble);

let run_body = true;

function testProxy(mode, a) {
  if (!run_body) return 0;
  let r = getUntagged(a);
  if (mode) r = handler_obj;
  g_const_handler = r;
  let it = Array.prototype.keys.call(r);
  sideEffect();
  return loadProxy(mode ? g_proxy : it, a);
}

function testWrapperLength(mode, a) {
  if (!run_body) return 0;
  let r = getUntagged(a);
  if (mode) r = s_wrap;
  g_const_wrap = r;
  let it = Array.prototype.keys.call(r);
  sideEffect();
  return loadWrapperLength(mode ? s_wrap : it, a);
}

function testHomomorphicDouble(mode, a) {
  if (!run_body) return 0;
  let r = getUntagged(a);
  if (mode) r = h1;
  g_const_homo = r;
  let it = Array.prototype.keys.call(r);
  sideEffect();
  return loadHomomorphicDouble(mode ? h1 : it, a);
}

function mainProxy(a) {
  return testProxy(0, a);
}

function mainWrapper(a) {
  return testWrapperLength(0, a);
}

function mainHomomorphic(a) {
  return testHomomorphicDouble(0, a);
}

%PrepareFunctionForOptimization(getUntagged);
%PrepareFunctionForOptimization(loadProxy);
%PrepareFunctionForOptimization(loadWrapperLength);
%PrepareFunctionForOptimization(loadHomomorphicDouble);
%PrepareFunctionForOptimization(testProxy);
%PrepareFunctionForOptimization(testWrapperLength);
%PrepareFunctionForOptimization(testHomomorphicDouble);
%PrepareFunctionForOptimization(mainProxy);
%PrepareFunctionForOptimization(mainWrapper);
%PrepareFunctionForOptimization(mainHomomorphic);

for (let i = 0; i < 5; i++) {
  getUntagged(i);
  loadProxy(g_proxy, i);
  loadWrapperLength(s_wrap, i);
  loadHomomorphicDouble(h1, i);
  loadHomomorphicDouble(h2, i);
  loadHomomorphicDouble(h3, i);
  loadHomomorphicDouble(h4, i);
  loadHomomorphicDouble(h5, i);
  testProxy(1, i);
  testWrapperLength(1, i);
  testHomomorphicDouble(1, i);
}

run_body = false;
assertEquals(0, mainProxy(0));
assertEquals(0, mainWrapper(0));
assertEquals(0, mainHomomorphic(0));

%OptimizeFunctionOnNextCall(mainProxy);
%OptimizeFunctionOnNextCall(mainWrapper);
%OptimizeFunctionOnNextCall(mainHomomorphic);

assertEquals(0, mainProxy(0));
assertEquals(0, mainWrapper(0));
assertEquals(0, mainHomomorphic(0));

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Trigger a lazy deopt inside FastNewObject via a getter on Proxy.prototype
// when new.target is a constant JSFunction without a prototype slot.
globalThis.cell = 1;
const state = {arm: false, ctor_ran: 0};

function C(a) {
  this.a = a;
  state.ctor_ran++;
}

function mk(...args) {
  return Reflect.construct(C, args, Proxy);
}

function outer(a) {
  return [globalThis.cell, mk(a)];
}

Object.defineProperty(Proxy, 'prototype', {
  configurable: true,
  get() {
    if (state.arm) {
      state.arm = false;
      globalThis.cell = 2;
    }
    return undefined;
  },
});

%PrepareFunctionForOptimization(C);
%PrepareFunctionForOptimization(mk);
%PrepareFunctionForOptimization(outer);
assertEquals(1, outer(1)[1].a);
assertEquals(2, outer(2)[1].a);
%OptimizeFunctionOnNextCall(outer);
assertEquals(3, outer(3)[1].a);

state.arm = true;
const before = state.ctor_ran;
const res = outer(7)[1];
assertEquals(before + 1, state.ctor_ran);
assertEquals(7, res.a);

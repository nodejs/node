// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Verify that a throwing base constructor and derived super chain are not
// skipped when a lazy deopt occurs inside FastNewObject.
globalThis.cell = 1;
const state = {arm: false, base_ran: 0, sub_ran: 0};

class Base {
  constructor(should_throw) {
    state.base_ran++;
    if (should_throw) throw new RangeError('boom');
    this.base_ok = true;
  }
}

class Sub extends Base {
  #secret = 123;
  constructor(should_throw) {
    super(should_throw);
    state.sub_ran++;
  }
  getSecret() {
    return this.#secret;
  }
}

function mk(...args) {
  return Reflect.construct(Sub, args, Proxy);
}

function outer(should_throw) {
  return [globalThis.cell, mk(should_throw)];
}

Object.defineProperty(Proxy, 'prototype', {
  configurable: true,
  get() {
    if (state.arm) {
      state.arm = false;
      globalThis.cell = 2;
    }
    return Sub.prototype;
  },
});

%PrepareFunctionForOptimization(Base);
%PrepareFunctionForOptimization(Sub);
%PrepareFunctionForOptimization(mk);
%PrepareFunctionForOptimization(outer);
assertEquals(123, outer(false)[1].getSecret());
assertEquals(123, outer(false)[1].getSecret());
%OptimizeFunctionOnNextCall(outer);
assertEquals(123, outer(false)[1].getSecret());

state.arm = true;
const base_before = state.base_ran;
const sub_before = state.sub_ran;
assertThrows(() => outer(true), RangeError);
assertEquals(base_before + 1, state.base_ran);
assertEquals(sub_before, state.sub_ran);

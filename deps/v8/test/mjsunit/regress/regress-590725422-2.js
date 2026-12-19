// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Trigger a lazy deopt inside FastNewObject via map-stability invalidation
// when new.target is a constant JSFunction whose prototype is a trap-less
// Proxy without running user JavaScript or GC.
const state = {ctor_ran: 0};

function C(val) {
  this[0] = val;
  state.ctor_ran++;
}
C.prototype.x = 42;
const c0 = new C(1);

function NT() {}
NT.prototype = {};

function mk(...args) {
  return Reflect.construct(C, args, NT);
}

function outer(val) {
  return [c0.x, mk(val)];
}

%PrepareFunctionForOptimization(C);
%PrepareFunctionForOptimization(mk);
%PrepareFunctionForOptimization(outer);
assertEquals(10, outer(10)[1][0]);
assertEquals(20, outer(20)[1][0]);
%OptimizeFunctionOnNextCall(outer);
assertEquals(30, outer(30)[1][0]);

NT.prototype = new Proxy({}, {});
const before = state.ctor_ran;
const res = outer(77)[1];
assertEquals(before + 1, state.ctor_ran);
assertEquals(77, res[0]);

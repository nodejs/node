// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --gc-global

// Trigger a lazy deopt inside FastNewObject via GC clearing weakly embedded
// objects in the optimized caller when target equals new.target and has no
// initial map at compile time.
const state = {ctor_ran: 0};

function C(a) {
  this.a = a;
  state.ctor_ran++;
}

let eph = (function() {
  function Eph() {
    this.k = 1;
  }
  return new Eph();
})();

function outer(obj, a, do_construct) {
  if (!do_construct) return obj.k;
  return new C(a);
}

%PrepareFunctionForOptimization(C);
%PrepareFunctionForOptimization(outer);
assertEquals(1, outer(eph, 0, false));
assertEquals(1, outer(eph, 0, false));
assertEquals(10, outer(null, 10, true).a);
assertEquals(20, outer(null, 20, true).a);

// Clear the initial map of C before compiling outer to force FastNewObject.
C.prototype = {};

%OptimizeFunctionOnNextCall(outer);
assertEquals(1, outer(eph, 0, false));

eph = null;
%SetAllocationTimeout(1, 1, false);
const before = state.ctor_ran;
const res = outer(null, 99, true);
%SetAllocationTimeout(-1, 0, true);
assertEquals(before + 1, state.ctor_ran);
assertEquals(99, res.a);

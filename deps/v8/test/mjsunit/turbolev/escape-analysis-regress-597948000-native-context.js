// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis

// Use top-level `var` declarations so no ScriptContext is created and
// top-level closures capture the NativeContext directly.
var m0 = 8;

var fn1 = () => 1;
var setD = x => {};
Object.defineProperty(Function.prototype, 'd', {set: setD, configurable: true});

var f_const = function() {
  'use strict';
  return m0;
};

var objD = {p0: 1, p1: 1, p2: 1, d: 1};
var otherD = {qd: objD};
var polyStoreD = (v, val) => {
  v.d = val;
};

// 1. Mismatched NativeContext hits embedder data slots (Context::get DCHECK).
var makeClosure1 = x => {
  const a0 = x + 1, a1 = x + 2, a2 = x + 3, a3 = x + 4;
  const a4 = x + 5, a5 = x + 6, a6 = x + 7, a7 = x + 8;
  return function inner1() {
    return a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7;
  };
};
var fnA1 = makeClosure1();
var fnB1 = makeClosure1();
function C1(f) {
  this.x = f;
}
C1.prototype.m = fn1;
C1.prototype.kk = fnA1;
var c1_1 = new f_const();
var c2_1 = new C1();
c2_1.y = 2;
var obj1 = {kk: fnA1, m: fn1};
var poly1 = v => v.m(v.kk().foo);
var trig1 = (o, od, flag) => {
  let tmp1 = objD.d;
  let tmp2 = obj1.m;
  let f2 = function() {
    'use strict';
    return m0;
  };
  let hd = {qd: f2};
  od.qd = f_const;
  polyStoreD(hd.qd);
  let c = new C1(f2);
  if (flag) c.y = 2;
  let h = {q: c};
  o.q = c1_1;
  return poly1(h.q);
};
var outer1 = (od, flag) => trig1(od, false, flag);
for (var g of [fnA1, fnB1, fn1, setD, polyStoreD, C1, poly1, trig1, outer1]) {
  %PrepareFunctionForOptimization(g);
}
for (var i = 0; i < 5; i++) {
  polyStoreD(objD);
  obj1.kk = fnB1;
  poly1(obj1);
  outer1(otherD, (i & 1) === 0);
}
%OptimizeFunctionOnNextCall(outer1);
assertEquals(1, outer1(otherD, false));

// 2. Mismatched NativeContext hits a non-JSAny read-only root slot (such as
// empty_fixed_array in serialized_objects / wasm_debug_maps) in a boolean
// branch (RootConstant::ToBoolean DCHECK).
var makeClosure2 = (() => {
  const start = 198;
  const count = 26;
  const decls = [];
  const keep = [];
  const checks = [];
  for (let i = 0; i < start + count; i++) {
    decls.push(`const a${i} = x + ${i};`);
    keep.push(`a${i}`);
    if (i >= start) {
      checks.push(`(a${i} ? 1.5 : 2.5)`);
    }
  }
  return new Function(
      'x',
      `${decls.join('\n')}
       const keep = () => ${keep.join(' + ')};
       return function inner2() { return ${checks.join(' + ')}; };`);
})();
var fnA2 = makeClosure2(1);
var fnB2 = makeClosure2(2);
function C2(f) {
  this.x = f;
}
C2.prototype.m2 = fn1;
C2.prototype.kk2 = fnA2;
var c1_2 = new f_const();
var c2_2 = new C2();
c2_2.y = 2;
var obj2 = {kk2: fnA2, m2: fn1};
var poly2 = v => v.m2(v.kk2().foo);
var trig2 = (o, od, flag) => {
  let tmp1 = objD.d;
  let tmp2 = obj2.m2;
  let f2 = function() {
    'use strict';
    return m0;
  };
  let hd = {qd2: f2};
  od.qd2 = f_const;
  polyStoreD(hd.qd2);
  let c = new C2(f2);
  if (flag) c.y = 2;
  let h = {q2: c};
  o.q2 = c1_2;
  return poly2(h.q2);
};
var otherD2 = {qd2: objD};
var outer2 = (od, flag) => trig2(od, false, flag);
for (var g of [fnA2, fnB2, fn1, setD, polyStoreD, C2, poly2, trig2, outer2]) {
  %PrepareFunctionForOptimization(g);
}
for (var i = 0; i < 5; i++) {
  polyStoreD(objD);
  obj2.kk2 = fnB2;
  poly2(obj2);
  outer2(otherD2, (i & 1) === 0);
}
%OptimizeFunctionOnNextCall(outer2);
assertEquals(1, outer2(otherD2, false));

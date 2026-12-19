// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis

let m0 = 8;
const makeClosure = x => {
  const a0 = x + 1, a1 = x + 2, a2 = x + 3, a3 = x + 4;
  const a4 = x + 5, a5 = x + 6, a6 = x + 7, a7 = x + 8;
  return function inner() {
    return a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7;
  };
};

const fn1 = () => 1;
const setD = x => {};
Object.defineProperty(Function.prototype, 'd', {set: setD, configurable: true});

const fnA = makeClosure();
const fnB = makeClosure();
const f_const = function() {
  'use strict';
  return m0;
};

const objD = {p0: 1, p1: 1, p2: 1, d: 1};
const otherD = {qd: objD};
const polyStoreD = (v, val) => {
  v.d = val;
};

function C(f) {
  this.x = f;
}
C.prototype.m = fn1;
C.prototype.kk = fnA;
const c1 = new f_const();
const c2 = new C();
c2.y = 2;

const obj = {kk: fnA, m: fn1};
const poly = v => v.m(v.kk().foo);

const trig = (o, od, flag) => {
  let tmp1 = objD.d;
  let tmp2 = obj.m;
  let f2 = function() {
    'use strict';
    return m0;
  };
  let hd = {qd: f2};
  od.qd = f_const;
  polyStoreD(hd.qd);
  let c = new C(f2);
  if (flag) c.y = 2;
  let h = {q: c};
  o.q = c1;
  return poly(h.q);
};

const outer = (od, flag) => trig(od, false, flag);
for (const g of [fnA, fnB, fn1, setD, polyStoreD, C, poly, trig, outer]) {
  %PrepareFunctionForOptimization(g);
}
for (let i = 0; i < 5; i++) {
  polyStoreD(objD);
  obj.kk = fnB;
  poly(obj);
  outer(otherD, (i & 1) === 0);
}
%OptimizeFunctionOnNextCall(outer);
assertEquals(1, outer(otherD, false));

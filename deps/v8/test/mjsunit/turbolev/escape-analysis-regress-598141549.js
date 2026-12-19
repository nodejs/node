// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis

function Empty() {}

const makeOuter = x => {
  const outerVar = x + 10;
  return () => {
    const innerVar = x + 1;
    return function inner() {
      return outerVar + innerVar;
    };
  };
};

const fn1 = () => 1;
const good = [1];
const setD = x => x.a;
const setE = x => {};
Object.defineProperty(Function.prototype, 'd', {set: setD, configurable: true});
Object.defineProperty(Function.prototype, 'e', {set: setE, configurable: true});

const fnA = makeOuter(1)();
const fnB = makeOuter(2)();
const fConst = function() {};

const objD = {p0: 1, p1: 1, d: 1, e: 1};
const otherD = {qd: objD};
const polyStoreD = (v, val) => {
  v.e = undefined;
  v.d = val;
};

function C(f) {
  this.x = f;
}
C.prototype.m = fn1;
C.prototype.kk = fnA;
const c1 = new fConst();
const c2 = new C();
c2.y = 2;

const obj = {kk: fnA, m: fn1};
const poly = v => v.m(v.kk().foo);

const trig = (o, od, val) => {
  if (o === null) return 0;
  let tmp = obj.m;
  let f2 = function() {};
  let hd = {qd: f2};
  od.qd = fConst;
  polyStoreD(hd.qd, val);
  let c = new C(f2);
  let h = {q: c};
  o.q = c1;
  return poly(h.q);
};

const outer = od => {
  let _ = objD.d;
  let empty = new Empty();
  return trig(od, false, empty);
};

for (const g of [
  Empty, fnA, fnB, fn1, setD, setE, polyStoreD, C, poly, trig, outer,
]) {
  %PrepareFunctionForOptimization(g);
}
for (let i = 0; i < 5; i++) {
  polyStoreD(objD, good);
  obj.kk = fnB;
  poly(obj);
  trig(otherD, false, good);
}
outer(null);
%OptimizeFunctionOnNextCall(outer);
assertEquals(1, outer(otherD));

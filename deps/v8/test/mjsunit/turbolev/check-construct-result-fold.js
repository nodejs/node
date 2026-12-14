// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan
// Flags: --max-turbolev-eager-inlined-bytecode-size=0

const kConstObj = {k: 42};
const kProxy = new Proxy({p: 7}, {});
const kUndetectable = %GetUndetectable();

class Base {
  constructor(x) {
    this.x = x;
  }
}

class Derived extends Base {
  constructor(x, y) {
    super(x);
    this.y = y;
  }
}

class DerivedReturnsObj extends Base {
  constructor(x) {
    super(x);
    return {custom: x + 1};
  }
}

class DerivedReturnsConst extends Base {
  constructor(x) {
    super(x);
    return kConstObj;
  }
}

class DerivedReturnsExotic extends Base {
  constructor(useProxy) {
    super(0);
    return useProxy ? kProxy : kUndetectable;
  }
}

class DerivedReturnsPrim extends Base {
  constructor(x) {
    super(x);
    if (x < 0) return x + 1;
    this.y = x;
  }
}

class DerivedAlwaysReturnsStr extends Base {
  constructor(x) {
    super(x);
    return x > 0 ? 'pos' : 'nonpos';
  }
}

function BaseReturnsImplicitUndef(x) {
  this.x = x;
}

function BaseReturnsInt(x) {
  this.x = x;
  return (x + 1) | 0;
}

function BaseReturnsString(x) {
  this.x = x;
  return x > 0 ? 'pos' : 'nonpos';
}

function BaseReturnsObj(x) {
  this.x = x;
  return {val: x + 1};
}

function BaseReturnsConst(x) {
  this.x = x;
  return kConstObj;
}

function BaseReturnsExotic(useProxy) {
  this.x = 1;
  return useProxy ? kProxy : kUndetectable;
}

function BaseReturnsMaybeObj(x) {
  this.x = x;
  return x > 0 ? {val: x + 1} : 123;
}

function makeDerived(x, y) { return new Derived(x, y); }
function makeDerivedObj(x) { return new DerivedReturnsObj(x); }
function makeDerivedConst(x) { return new DerivedReturnsConst(x); }
function makeDerivedExotic(u) { return new DerivedReturnsExotic(u); }
function makeDerivedPrim(x) { return new DerivedReturnsPrim(x); }
function makeDerivedAlwaysThrows(x) { return new DerivedAlwaysReturnsStr(x); }
function makeDerivedAlwaysThrowsInTry(x) {
  try {
    return new DerivedAlwaysReturnsStr(x);
  } catch (e) {
    return e instanceof TypeError;
  }
}
function makeBaseUndef(x) { return new BaseReturnsImplicitUndef(x); }
function makeBaseInt(x) { return new BaseReturnsInt(x); }
function makeBaseStr(x) { return new BaseReturnsString(x); }
function makeBaseObj(x) { return new BaseReturnsObj(x); }
function makeBaseConst(x) { return new BaseReturnsConst(x); }
function makeBaseExotic(u) { return new BaseReturnsExotic(u); }
function makeBaseMaybe(x) { return new BaseReturnsMaybeObj(x); }

// Folded CheckDerivedConstructResult as sole thrower in a try/catch.
function makeDerivedInTry(x, y) {
  try {
    return new Derived(x, y);
  } catch (e) {
    return null;
  }
}

// Loop phi fed by folded construct checks.
function makeInLoop(n) {
  let last = null;
  for (let i = 0; i < n; i++) {
    last = (i & 1) === 0 ? new Derived(i, i + 1) : new BaseReturnsObj(i);
  }
  return last;
}

// Non-eagerly inlined iterators exercising VisitBranchIfJSReceiver (both true
// and false folds, plus exotic JSReceiver results).
function makeIterResult(v, done) {
  return {value: v, done: done};
}

function makeExoticIterResult(done) {
  return done ? {value: 0, done: true} : kUndetectable;
}

function makeBadIterResult(v) {
  return (v + 1) | 0;
}

function iterateCustom(n) {
  let i = 0;
  const iterable = {
    [Symbol.iterator]() {
      return {
        next() {
          if (i >= n) return makeIterResult(0, true);
          return makeIterResult(i++, false);
        }
      };
    }
  };
  let sum = 0;
  for (let v of iterable) sum += v;
  return sum;
}

let exoticStep = 0;
function exoticNext() {
  return makeExoticIterResult(exoticStep++ > 0);
}
const exoticIter = { next: exoticNext };
function exoticGetIter() { return exoticIter; }
const exoticIterable = { [Symbol.iterator]: exoticGetIter };

function iterateExotic() {
  exoticStep = 0;
  let count = 0;
  for (let v of exoticIterable) count++;
  return count;
}

let badInput = 0;
function badNext() {
  return makeBadIterResult(badInput);
}
const badIter = { next: badNext };
function badGetIter() { return badIter; }
const badIterable = { [Symbol.iterator]: badGetIter };

function iterateBad(x) {
  badInput = x;
  for (let v of badIterable) return v;
  return -1;
}

const callers = [
  makeDerived, makeDerivedObj, makeDerivedConst, makeDerivedExotic,
  makeDerivedPrim, makeDerivedAlwaysThrows, makeDerivedAlwaysThrowsInTry,
  makeDerivedInTry, makeInLoop,
  makeBaseUndef, makeBaseInt, makeBaseStr, makeBaseObj, makeBaseConst,
  makeBaseExotic, makeBaseMaybe,
  iterateCustom, iterateExotic, iterateBad,
];

for (const fn of [
  Base, Derived, DerivedReturnsObj, DerivedReturnsConst, DerivedReturnsExotic,
  DerivedReturnsPrim, DerivedAlwaysReturnsStr, BaseReturnsImplicitUndef,
  BaseReturnsInt, BaseReturnsString, BaseReturnsObj, BaseReturnsConst,
  BaseReturnsExotic, BaseReturnsMaybeObj, makeIterResult, makeExoticIterResult,
  makeBadIterResult, exoticNext, exoticGetIter, badNext, badGetIter,
  ...callers,
]) {
  %PrepareFunctionForOptimization(fn);
}

function check() {
  assertEquals({x: 3, y: 4}, makeDerived(3, 4));
  assertEquals({custom: 6}, makeDerivedObj(5));
  assertSame(kConstObj, makeDerivedConst(5));
  assertSame(kProxy, makeDerivedExotic(true));
  assertSame(kUndetectable, makeDerivedExotic(false));
  assertEquals({x: 2, y: 2}, makeDerivedPrim(2));
  assertThrows(() => makeDerivedPrim(-1), TypeError);
  assertThrows(() => makeDerivedAlwaysThrows(1), TypeError);
  assertTrue(makeDerivedAlwaysThrowsInTry(1));
  assertEquals({x: 1, y: 2}, makeDerivedInTry(1, 2));
  assertEquals({val: 4}, makeInLoop(4));
  assertEquals(10, makeBaseUndef(10).x);
  assertEquals(10, makeBaseInt(10).x);
  assertEquals(10, makeBaseStr(10).x);
  assertEquals(-1, makeBaseStr(-1).x);
  assertEquals({val: 11}, makeBaseObj(10));
  assertSame(kConstObj, makeBaseConst(10));
  assertSame(kProxy, makeBaseExotic(true));
  assertSame(kUndetectable, makeBaseExotic(false));
  assertEquals({val: 6}, makeBaseMaybe(5));
  assertEquals(-5, makeBaseMaybe(-5).x);
  assertEquals(6, iterateCustom(4));
  assertEquals(1, iterateExotic());
  assertThrows(() => iterateBad(5), TypeError);
}

// 3 warmups so object literals and closures settle full feedback before opt.
check();
check();
check();

for (const fn of callers) %OptimizeFunctionOnNextCall(fn);
check();
for (const fn of callers) assertOptimized(fn);

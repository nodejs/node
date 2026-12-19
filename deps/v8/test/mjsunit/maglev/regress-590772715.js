// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --max-maglev-inlined-bytecode-size=460

function addOne(x) {
  return x + 1;
}
%PrepareFunctionForOptimization(addOne);
addOne(1);
addOne(2);

function throwRefErrorUncaught(a) {
  let cond = 1;
  switch (0) {
    case 1:
      let y = 1;
    default:
      while (true) {
        for (let i = 0; i < 1; i++) {}
        let z = (a + 0.5) | 0;
        if (a === 99) {
          let dead = y;
          let s = addOne(a);
          if (a > 0) return addOne(s) | 0;
          return dead;
        }
        if (cond === 1) return z;
        y = 2;
      }
  }
}

%PrepareFunctionForOptimization(throwRefErrorUncaught);
throwRefErrorUncaught(0);
throwRefErrorUncaught(1);
assertThrows(() => throwRefErrorUncaught(99), ReferenceError);
%OptimizeFunctionOnNextCall(throwRefErrorUncaught);
assertEquals(1, throwRefErrorUncaught(1));
assertThrows(() => throwRefErrorUncaught(99), ReferenceError);

function throwRefErrorCaught(a) {
  let cond = 1;
  try {
    switch (1) {
      case 0:
        let y = 1;
      case 1:
        while (true) {
          for (let i = 0; i < 1; i++) {}
          let z = (a + 0.5) | 0;
          if (a === 99) return y;
          if (cond === 1) return z;
          y = 2;
        }
    }
  } catch (e) {
    return e instanceof ReferenceError ? 77 : -1;
  }
}

%PrepareFunctionForOptimization(throwRefErrorCaught);
throwRefErrorCaught(0);
throwRefErrorCaught(99);
%OptimizeFunctionOnNextCall(throwRefErrorCaught);
assertEquals(1, throwRefErrorCaught(1));
assertEquals(77, throwRefErrorCaught(99));

function throwRefErrorElided(a) {
  let cond = 1;
  try {
    switch (0) {
      case 0:
        let y = 42;
      case 1:
        while (true) {
          for (let i = 0; i < 1; i++) {}
          let z = (a + 0.5) | 0;
          if (a === 99) return y;
          if (cond === 1) return z;
          y = 2;
        }
    }
  } catch (e) {
    return -1;
  }
}

%PrepareFunctionForOptimization(throwRefErrorElided);
throwRefErrorElided(0);
throwRefErrorElided(99);
%OptimizeFunctionOnNextCall(throwRefErrorElided);
assertEquals(1, throwRefErrorElided(1));
assertEquals(42, throwRefErrorElided(99));

const kBaseObj = {z: 42};
class ConstBase {
  constructor() {
    return kBaseObj;
  }
}
class DerivedSuperChecks extends ConstBase {
  constructor(a) {
    let cond = 1;
    switch (0) {
      case 0:
        super();
      case 1:
        while (true) {
          for (let i = 0; i < 1; i++) {}
          let z = (a + 0.5) | 0;
          if (a === 99) return this;
          if (a === 98) {
            super();
            return this;
          }
          if (cond === 1) return {z};
          super();
        }
    }
  }
}

%PrepareFunctionForOptimization(ConstBase);
%PrepareFunctionForOptimization(DerivedSuperChecks);
new DerivedSuperChecks(0);
new DerivedSuperChecks(99);
assertThrows(() => new DerivedSuperChecks(98), ReferenceError);
%OptimizeFunctionOnNextCall(DerivedSuperChecks);
assertEquals(1, new DerivedSuperChecks(1).z);
assertSame(kBaseObj, new DerivedSuperChecks(99));
assertThrows(() => new DerivedSuperChecks(98), ReferenceError);

class DerivedSuperNotCalled extends ConstBase {
  constructor(a) {
    let cond = 1;
    switch (1) {
      case 0:
        super();
      case 1:
        while (true) {
          for (let i = 0; i < 1; i++) {}
          let z = (a + 0.5) | 0;
          if (a === 99) return this;
          if (a === 98) {
            super();
            return this;
          }
          if (cond === 1) return {z};
          super();
        }
    }
  }
}
function makeDerivedSuperNotCalled(a) {
  return new DerivedSuperNotCalled(a);
}

%PrepareFunctionForOptimization(DerivedSuperNotCalled);
%PrepareFunctionForOptimization(makeDerivedSuperNotCalled);
makeDerivedSuperNotCalled(0);
makeDerivedSuperNotCalled(98);
assertThrows(() => makeDerivedSuperNotCalled(99), ReferenceError);
%OptimizeFunctionOnNextCall(makeDerivedSuperNotCalled);
assertEquals(1, makeDerivedSuperNotCalled(1).z);
assertSame(kBaseObj, makeDerivedSuperNotCalled(98));
assertThrows(() => makeDerivedSuperNotCalled(99), ReferenceError);

function clobber() {}
%NeverOptimizeFunction(clobber);

Boolean.prototype.tag = 1;
function logicalNotTrue(a) {
  let acc = false;
  for (let outer = 0; outer < 2; outer++) {
    let b = true;
    let cond = 1;
    while (true) {
      for (let i = 0; i < 1; i++) {}
      let z = (a + 0.5) | 0;
      b.tag;
      clobber();
      acc = !b;
      if (a === 99) return !b;
      if (a === 98) return !acc;
      if (cond === 1) break;
      b = false;
    }
  }
  return acc;
}

%PrepareFunctionForOptimization(logicalNotTrue);
logicalNotTrue(0);
logicalNotTrue(99);
logicalNotTrue(98);
%OptimizeFunctionOnNextCall(logicalNotTrue);
assertEquals(false, logicalNotTrue(1));
assertEquals(false, logicalNotTrue(99));
assertEquals(true, logicalNotTrue(98));

function logicalNotFalse(a) {
  let acc = true;
  for (let outer = 0; outer < 2; outer++) {
    let b = false;
    let cond = 1;
    while (true) {
      for (let i = 0; i < 1; i++) {}
      let z = (a + 0.5) | 0;
      b.tag;
      clobber();
      acc = !b;
      if (a === 99) return !b;
      if (a === 98) return !acc;
      if (cond === 1) break;
      b = true;
    }
  }
  return acc;
}

%PrepareFunctionForOptimization(logicalNotFalse);
logicalNotFalse(0);
logicalNotFalse(99);
logicalNotFalse(98);
%OptimizeFunctionOnNextCall(logicalNotFalse);
assertEquals(true, logicalNotFalse(1));
assertEquals(true, logicalNotFalse(99));
assertEquals(false, logicalNotFalse(98));

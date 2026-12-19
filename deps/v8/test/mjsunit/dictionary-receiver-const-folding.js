// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev
// Flags: --optimize-on-next-call-optimizes-to-maglev
// Flags: --dict-property-const-folding

function createDictNamespace(propCount) {
  const ns = {};
  for (let i = 0; i < propCount; i++) {
    ns['p_' + i] = i;
  }
  ns.CONST_ADD = 10;
  ns.foo = function(x) {
    return (x + ns.CONST_ADD) | 0;
  };
  ns.boundAdd = (function(base, x) {
    return (base + x) | 0;
  }).bind(null, 5);
  ns.mutatedBeforeOpt = 1;
  ns.mutatedBeforeOpt = 2;
  return ns;
}

if (!%IsDictPropertyConstTrackingEnabled()) quit();

// 1. Test constant-folding of kConst data and function properties (including
// JSFunction and JSBoundFunction) on a dictionary-mode object (> 1100
// properties), followed by clean deoptimization when overwritten and stable
// recompilation afterwards.
(function testDictConstantFoldingAndOverwrite() {
  const _ = createDictNamespace(1150);
  assertFalse(%HasFastProperties(_));

  function caller(x) {
    return _.foo(x) + _.boundAdd(x) + _.CONST_ADD;
  }

  %PrepareFunctionForOptimization(_.foo);
  %PrepareFunctionForOptimization(caller);
  for (let i = 0; i < 20; i++) {
    assertEquals(2 * i + 25, caller(i));
  }

  %OptimizeFunctionOnNextCall(caller);
  assertEquals(69, caller(22));
  assertOptimized(caller);

  // Overwrite _.CONST_ADD: caller must deoptimize cleanly and see the new Smi.
  _.CONST_ADD = 100;
  assertEquals(249, caller(22));

  // Re-optimizing after overwrite should not speculate on the now-mutable
  // property and should not deopt when overwritten again.
  %PrepareFunctionForOptimization(_.foo);
  %PrepareFunctionForOptimization(caller);
  for (let i = 0; i < 20; i++) {
    assertEquals(2 * i + 205, caller(i));
  }
  %OptimizeFunctionOnNextCall(caller);
  assertEquals(249, caller(22));
  assertOptimized(caller);

  _.CONST_ADD = 200;
  assertEquals(449, caller(22));
  assertOptimized(caller);

  // Overwrite _.foo: caller must deoptimize cleanly and return the new result.
  _.foo = function(x) {
    return (x * 2) | 0;
  };
  assertEquals(271, caller(22));

  %PrepareFunctionForOptimization(caller);
  for (let i = 0; i < 20; i++) {
    assertEquals(i * 3 + 205, caller(i));
  }
  %OptimizeFunctionOnNextCall(caller);
  assertEquals(271, caller(22));
  assertOptimized(caller);

  _.foo = function(x) {
    return (x * 3) | 0;
  };
  assertEquals(293, caller(22));
  assertOptimized(caller);
})();

// 2. Test clean deoptimization when a constant-folded dictionary property is
// overwritten, deleted, or reconfigured to an accessor/data value.
(function testDictConstOverwriteDeleteAndAccessor() {
  const _ = createDictNamespace(1150);
  assertFalse(%HasFastProperties(_));

  _.constVal = 10;
  function readConstAndMutated() {
    return _.constVal + _.mutatedBeforeOpt;
  }

  %PrepareFunctionForOptimization(readConstAndMutated);
  for (let i = 0; i < 20; i++) {
    assertEquals(12, readConstAndMutated());
  }
  %OptimizeFunctionOnNextCall(readConstAndMutated);
  assertEquals(12, readConstAndMutated());
  assertOptimized(readConstAndMutated);

  // Overwriting mutatedBeforeOpt should NOT deopt readConstAndMutated because
  // its dictionary entry was already kMutable before optimization.
  _.mutatedBeforeOpt = 5;
  assertEquals(15, readConstAndMutated());
  assertOptimized(readConstAndMutated);

  // Overwriting constVal for the first time must deopt cleanly.
  _.constVal = 100;
  assertEquals(105, readConstAndMutated());

  // Test delete of a constant-folded dictionary property.
  _.toDelete = 77;
  function readToDelete() {
    return _.toDelete;
  }
  %PrepareFunctionForOptimization(readToDelete);
  for (let i = 0; i < 20; i++) {
    assertEquals(77, readToDelete());
  }
  %OptimizeFunctionOnNextCall(readToDelete);
  assertEquals(77, readToDelete());
  assertOptimized(readToDelete);

  delete _.toDelete;
  assertEquals(undefined, readToDelete());

  // Test Object.defineProperty reconfiguring a constant-folded dictionary
  // property to an accessor.
  _.toAccessor = 33;
  function readToAccessor() {
    return _.toAccessor;
  }
  %PrepareFunctionForOptimization(readToAccessor);
  for (let i = 0; i < 20; i++) {
    assertEquals(33, readToAccessor());
  }
  %OptimizeFunctionOnNextCall(readToAccessor);
  assertEquals(33, readToAccessor());
  assertOptimized(readToAccessor);

  Object.defineProperty(_, 'toAccessor', {
    get() {
      return 999;
    },
    configurable: true,
  });
  assertEquals(999, readToAccessor());

  // Test Object.defineProperty reconfiguring a constant-folded dictionary
  // data property with a new value (LookupIterator::ReconfigureDataProperty).
  _.toReconfigData = 111;
  function readToReconfigData() {
    return _.toReconfigData;
  }
  %PrepareFunctionForOptimization(readToReconfigData);
  for (let i = 0; i < 20; i++) {
    assertEquals(111, readToReconfigData());
  }
  %OptimizeFunctionOnNextCall(readToReconfigData);
  assertEquals(111, readToReconfigData());
  assertOptimized(readToReconfigData);

  Object.defineProperty(_, 'toReconfigData', {
    value: 777,
    writable: true,
    enumerable: true,
    configurable: true,
  });
  assertEquals(777, readToReconfigData());
  assertFalse(%HasOwnConstDataProperty(_, 'toReconfigData'));

  // Re-optimizing after ReconfigureDataProperty should not speculate on the
  // now-mutable property.
  %PrepareFunctionForOptimization(readToReconfigData);
  for (let i = 0; i < 20; i++) {
    assertEquals(777, readToReconfigData());
  }
  %OptimizeFunctionOnNextCall(readToReconfigData);
  assertEquals(777, readToReconfigData());
  assertOptimized(readToReconfigData);

  Object.defineProperty(_, 'toReconfigData', {value: 888});
  assertEquals(888, readToReconfigData());
  assertOptimized(readToReconfigData);

  // Overwriting a dictionary property with the exact same value keeps it
  // kConst and constant-foldable until mutated to a different value.
  _.sameValFlag = false;
  _.sameValFlag = false;
  assertTrue(%HasOwnConstDataProperty(_, 'sameValFlag'));

  function checkSameValFlag() {
    return _.sameValFlag ? 100 : 7;
  }
  %PrepareFunctionForOptimization(checkSameValFlag);
  for (let i = 0; i < 20; i++) {
    assertEquals(7, checkSameValFlag());
  }
  %OptimizeFunctionOnNextCall(checkSameValFlag);
  assertEquals(7, checkSameValFlag());
  assertOptimized(checkSameValFlag);

  _.sameValFlag = true;
  assertEquals(100, checkSameValFlag());

  // Constant-folding a dictionary function property inside a try-catch block.
  _.inTryCatch = (x) => 123 + x;
  function callInTryCatch(x) {
    try {
      return _.inTryCatch(x);
    } catch (e) {
      return -1;
    }
  }
  %PrepareFunctionForOptimization(_.inTryCatch);
  %PrepareFunctionForOptimization(callInTryCatch);
  for (let i = 0; i < 20; i++) {
    assertEquals(123 + i, callInTryCatch(i));
  }
  %OptimizeFunctionOnNextCall(callInTryCatch);
  assertEquals(133, callInTryCatch(10));
  assertOptimized(callInTryCatch);

  _.inTryCatch = (x) => 200 + x;
  assertEquals(210, callInTryCatch(10));
})();

// 3. Test all JS value types on kConst dictionary properties: Smi, HeapNumber
// (normal, -0.0, NaN), String (internalized, non-internalized, ThinString),
// BigInt, Symbol, Oddballs (true, false, null, undefined), JSObject, and
// JSProxy.
(function testDictAllPropertyTypes() {
  const _ = createDictNamespace(1150);
  assertFalse(%HasFastProperties(_));

  const symA = Symbol('symA');
  const symB = Symbol('symB');
  const proxyTarget = {v: 1};
  const proxyObj = new Proxy(proxyTarget, {});
  const sink = {};
  const dynStr = 'dyn_str_' + Math.random();
  const thinStr = 'thin_str_' + Math.random();
  sink[thinStr] = 1;  // Internalize in place into a ThinString.

  _.smiVal = 10;
  _.floatVal = 1.5;
  _.negZero = -0.0;
  _.nanToUndef = NaN;
  _.nanToNum = NaN;
  _.strVal = 'hello';
  _.dynStrVal = dynStr;
  _.thinStrVal = thinStr;
  _.bigIntVal = 123n;
  _.symVal = symA;
  _.trueVal = true;
  _.falseVal = false;
  _.nullVal = null;
  _.undefVal = undefined;
  _.objVal = {v: 1};
  _.proxyVal = proxyObj;

  function readSmi() {
    return _.smiVal;
  }
  function readFloat() {
    return _.floatVal;
  }
  function readNegZeroDiv() {
    return 1 / _.negZero;
  }
  function readNaNToUndef() {
    return _.nanToUndef;
  }
  function readNaNToNum() {
    return _.nanToNum;
  }
  function readStr() {
    return _.strVal;
  }
  function readDynStr() {
    return _.dynStrVal;
  }
  function readThinStr() {
    return _.thinStrVal;
  }
  function readBigInt() {
    return _.bigIntVal;
  }
  function readSym() {
    return _.symVal;
  }
  function readOddballs() {
    return [_.trueVal, _.falseVal, _.nullVal, _.undefVal];
  }
  function readObj() {
    return _.objVal.v;
  }
  function readProxy() {
    return _.proxyVal.v;
  }

  const fns = [
    readSmi,
    readFloat,
    readNegZeroDiv,
    readNaNToUndef,
    readNaNToNum,
    readStr,
    readDynStr,
    readThinStr,
    readBigInt,
    readSym,
    readOddballs,
    readObj,
    readProxy,
  ];
  for (const fn of fns) %PrepareFunctionForOptimization(fn);

  for (let i = 0; i < 20; i++) {
    assertEquals(10, readSmi());
    assertEquals(1.5, readFloat());
    assertEquals(-Infinity, readNegZeroDiv());
    assertTrue(Number.isNaN(readNaNToUndef()));
    assertTrue(Number.isNaN(readNaNToNum()));
    assertEquals('hello', readStr());
    assertEquals(dynStr, readDynStr());
    assertEquals(thinStr, readThinStr());
    assertEquals(123n, readBigInt());
    assertEquals(symA, readSym());
    assertEquals([true, false, null, undefined], readOddballs());
    assertEquals(1, readObj());
    assertEquals(1, readProxy());
  }

  for (const fn of fns) %OptimizeFunctionOnNextCall(fn);

  assertEquals(10, readSmi());
  assertEquals(1.5, readFloat());
  assertEquals(-Infinity, readNegZeroDiv());
  assertTrue(Number.isNaN(readNaNToUndef()));
  assertTrue(Number.isNaN(readNaNToNum()));
  assertEquals('hello', readStr());
  assertEquals(dynStr, readDynStr());
  assertEquals(thinStr, readThinStr());
  assertEquals(123n, readBigInt());
  assertEquals(symA, readSym());
  assertEquals([true, false, null, undefined], readOddballs());
  assertEquals(1, readObj());
  assertEquals(1, readProxy());
  for (const fn of fns) assertOptimized(fn);

  // Overwriting Smi with HeapNumber/new Smi must deopt cleanly.
  _.smiVal = 2.5;
  assertEquals(2.5, readSmi());

  // Overwriting 1.5 with 2.5 must deopt cleanly.
  _.floatVal = 2.5;
  assertEquals(2.5, readFloat());

  // Overwriting -0.0 with +0.0 (Smi 0) must deopt cleanly and return +Infinity.
  _.negZero = 0.0;
  assertEquals(Infinity, readNegZeroDiv());

  // Overwriting NaN with undefined must NOT confuse undefined with NaN!
  _.nanToUndef = undefined;
  assertEquals(undefined, readNaNToUndef());

  // Overwriting NaN with 42 must deopt cleanly and return 42.
  _.nanToNum = 42;
  assertEquals(42, readNaNToNum());

  // Strings: internalized strings are constant-folded and deopt on overwrite,
  // whereas non-internalized strings and ThinStrings are not speculated on and
  // keep optimized code intact on overwrite.
  _.strVal = 'world';
  assertEquals('world', readStr());
  _.dynStrVal = 'updated_dyn';
  assertEquals('updated_dyn', readDynStr());
  assertOptimized(readDynStr);
  _.thinStrVal = 'updated_thin';
  assertEquals('updated_thin', readThinStr());
  assertOptimized(readThinStr);

  // BigInt and Symbol.
  _.bigIntVal = 456n;
  assertEquals(456n, readBigInt());
  _.symVal = symB;
  assertEquals(symB, readSym());

  // Oddballs.
  _.undefVal = 'defined';
  assertEquals([true, false, null, 'defined'], readOddballs());

  // Plain JSObject and JSProxy.
  _.objVal = {v: 2};
  assertEquals(2, readObj());
  _.proxyVal = {v: 9};
  assertEquals(9, readProxy());
})();

// 4. Test slow-to-fast dictionary migration (%ToFastProperties) after
// constant-folding dictionary properties.
(function testDictToFastMigration() {
  const ns = {};
  for (let i = 0; i < 20; i++) {
    ns['p_' + i] = i;
  }
  // Force dictionary mode via delete without exceeding max fast descriptors,
  // so %ToFastProperties can migrate it back to fast properties.
  ns.temp = 1;
  delete ns.temp;
  assertFalse(%HasFastProperties(ns));

  ns.prop = 'before_fast';
  ns.fn = () => 'fn_before_fast';
  assertTrue(%HasOwnConstDataProperty(ns, 'prop'));
  assertTrue(%HasOwnConstDataProperty(ns, 'fn'));

  function readPropAndCall() {
    return ns.prop + ':' + ns.fn();
  }
  %PrepareFunctionForOptimization(ns.fn);
  %PrepareFunctionForOptimization(readPropAndCall);
  for (let i = 0; i < 20; i++) {
    assertEquals('before_fast:fn_before_fast', readPropAndCall());
  }
  %OptimizeFunctionOnNextCall(readPropAndCall);
  assertEquals('before_fast:fn_before_fast', readPropAndCall());
  assertOptimized(readPropAndCall);

  %ToFastProperties(ns);
  assertTrue(%HasFastProperties(ns));
  ns.prop = 'after_fast';
  ns.fn = () => 'fn_after_fast';
  assertEquals('after_fast:fn_after_fast', readPropAndCall());
})();

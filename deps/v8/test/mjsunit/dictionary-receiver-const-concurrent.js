// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --concurrent-recompilation
// Flags: --stress-gc-during-compilation --maglev
// Flags: --optimize-on-next-call-optimizes-to-maglev
// Flags: --dict-property-const-folding

if (!%IsDictPropertyConstTrackingEnabled()) quit();

function makeDictNamespace() {
  const ns = Object.create(null);
  ns.constVal = 42;
  ns.constFloat = 1.5;
  ns.constStr = 'const_str';
  ns.constObj = {x: 7};
  ns.constFn = () => 42;
  ns.mutatedSmi = 100;
  ns.mutatedFn = () => 100;
  ns.deletedVal = 200;
  ns.deletedFn = () => 200;
  ns.reconfigAccessorFn = () => 300;
  ns.reconfigAccessorSmi = 400;
  ns.reconfigAccessorNaN = NaN;
  // Construct a non-internalized string at runtime so using it as a property
  // key later turns it into a ThinString in place.
  ns.thinStr = 'non_internalized_' + Math.random();
  assertFalse(%HasFastProperties(ns));
  return ns;
}

// 1. Unmutated kConst dictionary properties (data & functions) succeed under
// --stress-gc-during-compilation.
(function testValidConcurrentInstall() {
  const ns = makeDictNamespace();
  function loadConst() {
    return (
        ns.constVal +
        ns.constFloat +
        ns.constObj.x +
        ns.constFn() +
        ns.constStr.length);
  }
  %PrepareFunctionForOptimization(ns.constFn);
  %PrepareFunctionForOptimization(loadConst);
  assertEquals(101.5, loadConst());
  assertEquals(101.5, loadConst());
  %DisableOptimizationFinalization();
  %OptimizeFunctionOnNextCall(loadConst, 'concurrent');
  loadConst();
  %WaitForBackgroundOptimization();
  %FinalizeOptimization();
  assertEquals(101.5, loadConst());
})();

// 2. Mutating a kConst dictionary property (Smi or function) while background
// compilation is waiting for finalization deoptimizes cleanly on the runtime
// CheckValue guard when executed.
(function testMutateBeforeFinalize() {
  const ns = makeDictNamespace();
  function loadMutSmi() {
    return ns.mutatedSmi;
  }
  %PrepareFunctionForOptimization(loadMutSmi);
  assertEquals(100, loadMutSmi());
  assertEquals(100, loadMutSmi());
  %DisableOptimizationFinalization();
  %OptimizeFunctionOnNextCall(loadMutSmi, 'concurrent');
  loadMutSmi();
  %WaitForBackgroundOptimization();
  ns.mutatedSmi = 101;
  %FinalizeOptimization();
  assertEquals(101, loadMutSmi());
  assertUnoptimized(loadMutSmi);

  const replacement = () => 101;
  function loadMutFn() {
    return ns.mutatedFn();
  }
  %PrepareFunctionForOptimization(ns.mutatedFn);
  %PrepareFunctionForOptimization(loadMutFn);
  assertEquals(100, loadMutFn());
  assertEquals(100, loadMutFn());
  %DisableOptimizationFinalization();
  %OptimizeFunctionOnNextCall(loadMutFn, 'concurrent');
  loadMutFn();
  %WaitForBackgroundOptimization();
  ns.mutatedFn = replacement;
  %FinalizeOptimization();
  assertEquals(101, loadMutFn());
  assertUnoptimized(loadMutFn);
})();

// 3. Deleting a kConst dictionary property (Smi or function) before
// finalization deoptimizes cleanly on the runtime CheckValue guard.
(function testDeleteBeforeFinalize() {
  const ns = makeDictNamespace();
  function loadDelVal() {
    return ns.deletedVal;
  }
  %PrepareFunctionForOptimization(loadDelVal);
  assertEquals(200, loadDelVal());
  assertEquals(200, loadDelVal());
  %DisableOptimizationFinalization();
  %OptimizeFunctionOnNextCall(loadDelVal, 'concurrent');
  loadDelVal();
  %WaitForBackgroundOptimization();
  delete ns.deletedVal;
  %FinalizeOptimization();
  assertEquals(undefined, loadDelVal());
  assertUnoptimized(loadDelVal);

  const origFn = ns.deletedFn;
  function loadDelFn() {
    return ns.deletedFn;
  }
  %PrepareFunctionForOptimization(loadDelFn);
  assertEquals(origFn, loadDelFn());
  assertEquals(origFn, loadDelFn());
  %DisableOptimizationFinalization();
  %OptimizeFunctionOnNextCall(loadDelFn, 'concurrent');
  loadDelFn();
  %WaitForBackgroundOptimization();
  delete ns.deletedFn;
  %FinalizeOptimization();
  assertEquals(undefined, loadDelFn());
  assertUnoptimized(loadDelFn);
})();

// 4. Reconfiguring a kConst dictionary property (function, Smi, or NaN) to an
// accessor before finalization deoptimizes cleanly on the runtime guard and
// never leaks an AccessorPair.
(function testAccessorReconfigBeforeFinalize() {
  const ns = makeDictNamespace();

  const origFn = ns.reconfigAccessorFn;
  function loadAccessorFn() {
    return ns.reconfigAccessorFn;
  }
  %PrepareFunctionForOptimization(loadAccessorFn);
  assertEquals(origFn, loadAccessorFn());
  assertEquals(origFn, loadAccessorFn());
  %DisableOptimizationFinalization();
  %OptimizeFunctionOnNextCall(loadAccessorFn, 'concurrent');
  loadAccessorFn();
  %WaitForBackgroundOptimization();
  Object.defineProperty(ns, 'reconfigAccessorFn', {
    get: () => 303,
    configurable: true,
  });
  %FinalizeOptimization();
  assertEquals(303, loadAccessorFn());
  assertUnoptimized(loadAccessorFn);

  function loadAccessorSmi() {
    return ns.reconfigAccessorSmi;
  }
  %PrepareFunctionForOptimization(loadAccessorSmi);
  assertEquals(400, loadAccessorSmi());
  assertEquals(400, loadAccessorSmi());
  %DisableOptimizationFinalization();
  %OptimizeFunctionOnNextCall(loadAccessorSmi, 'concurrent');
  loadAccessorSmi();
  %WaitForBackgroundOptimization();
  Object.defineProperty(ns, 'reconfigAccessorSmi', {
    get: () => 404,
    configurable: true,
  });
  %FinalizeOptimization();
  assertEquals(404, loadAccessorSmi());
  assertUnoptimized(loadAccessorSmi);

  function loadAccessorNaN() {
    return ns.reconfigAccessorNaN;
  }
  %PrepareFunctionForOptimization(loadAccessorNaN);
  assertTrue(Number.isNaN(loadAccessorNaN()));
  assertTrue(Number.isNaN(loadAccessorNaN()));
  %DisableOptimizationFinalization();
  %OptimizeFunctionOnNextCall(loadAccessorNaN, 'concurrent');
  loadAccessorNaN();
  %WaitForBackgroundOptimization();
  Object.defineProperty(ns, 'reconfigAccessorNaN', {
    get: () => 505,
    configurable: true,
  });
  %FinalizeOptimization();
  assertEquals(505, loadAccessorNaN());
  assertUnoptimized(loadAccessorNaN);
})();

// 5. Internalizing a non-internalized string property value in-place into a
// ThinString before finalization continues to return the exact string cleanly
// (both before and after GC shortcuts the ThinString).
(function testThinStringBeforeFinalize() {
  const ns = makeDictNamespace();
  const expected = ns.thinStr;
  const sink = {};
  function loadStr() {
    return ns.thinStr;
  }
  %PrepareFunctionForOptimization(loadStr);
  assertEquals(expected, loadStr());
  assertEquals(expected, loadStr());
  %DisableOptimizationFinalization();
  %OptimizeFunctionOnNextCall(loadStr, 'concurrent');
  loadStr();
  %WaitForBackgroundOptimization();
  sink[expected] = 1;
  %FinalizeOptimization();
  assertEquals(expected, loadStr());
})();

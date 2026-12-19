// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Checks restart frame with inlined constructors, construct stubs, and extra arguments.');

session.setupScriptMap();

contextGroup.addScript(`
const state = { shouldBreak: false, log: [] };

function breaker(v) {
  state.log.push('breaker');
  if (state.shouldBreak) {
    state.shouldBreak = false;
    debugger;
  }
  return v;
}

function helper(a) {
  state.log.push('helper');
  return breaker(a + 1);
}

class Derived extends Number {
  #m() { return 10; }
  constructor(x) {
    state.log.push('Derived');
    super(helper(x));
  }
  get() { return this.#m() + this.valueOf(); }
}

function outerWithCtor(x) {
  state.log.push('outerWithCtor');
  return new Derived(x).get();
}

function extraHelper(a) {
  'use strict';
  state.log.push('extraHelper:' + a + ':' + arguments.length + ':' + arguments[2]);
  return breaker(a + arguments[1] + arguments[2]);
}

function outerWithExtraArgs(x) {
  state.log.push('outerWithExtraArgs');
  return extraHelper(x, 20, 30);
}

function ctorHelper(a) {
  state.log.push('ctorHelper');
  return breaker(a + 1);
}

class OuterCtor extends Number {
  #m() { return 20; }
  constructor(x) {
    state.log.push('OuterCtor');
    super(ctorHelper(x));
  }
  get() { return this.#m() + this.valueOf(); }
}

class NonInlinedDerived extends Number {
  #m() { return 30; }
  constructor(x) {
    state.log.push('NonInlinedDerived');
    super(breaker(x));
  }
  get() { return this.#m() + this.valueOf(); }
}

function outerCallingNonInlinedDerived(x) {
  state.log.push('outerCallingNonInlinedDerived');
  return new NonInlinedDerived(x).get();
}

function NonInlinedPlain(x) {
  state.log.push('NonInlinedPlain');
  this.x = breaker(x);
  this.hasNewTarget = new.target === NonInlinedPlain;
}

function outerCallingNonInlinedPlain(x) {
  state.log.push('outerCallingNonInlinedPlain');
  const o = new NonInlinedPlain(x);
  return o.x + ':' + o.hasNewTarget;
}

function optCtorHelper(a) {
  state.log.push('optCtorHelper');
  return breaker(a + 1);
}

// Recursive-guarded constructor whose bytecode size exceeds
// --max-inlined-bytecode-size (460) and --max-inlined-bytecode-size-cumulative
// (920) so it can be optimized itself while not being inlined into its
// optimized caller under either Maglev or TurboFan (--no-maglev, e.g. on ia32).
function NonInlinedOptPlain(x, recurse) {
  state.log.push('NonInlinedOptPlain');
  if (recurse) {
    // Unexecuted bytecode-size padding to prevent TurboFan/Maglev inlining.
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x; x += x;
    return new NonInlinedOptPlain(x, false);
  }
  this.x = optCtorHelper(x);
  this.hasNewTarget = new.target === NonInlinedOptPlain;
}

function outerCallingNonInlinedOptPlain(x) {
  state.log.push('outerCallingNonInlinedOptPlain');
  const o = new NonInlinedOptPlain(x, false);
  return o.x + ':' + o.hasNewTarget;
}

function promiseExecutor(resolve) {
  state.log.push('promiseExecutor');
  resolve(breaker(9));
}

function outerPromise() {
  state.log.push('outerPromise');
  new Promise(promiseExecutor);
  return 'ok';
}

function plainHelper(a) {
  state.log.push('plainHelper');
  return breaker(a + 1);
}

function InlinedPlain(x) {
  state.log.push('InlinedPlain');
  this.x = plainHelper(x);
  this.hasNewTarget = new.target === InlinedPlain;
}

function outerWithInlinedPlain(x) {
  state.log.push('outerWithInlinedPlain');
  const o = new InlinedPlain(x);
  return o.x + ':' + o.hasNewTarget;
}

%NeverOptimizeFunction(breaker);
%NeverOptimizeFunction(NonInlinedDerived);
%NeverOptimizeFunction(NonInlinedPlain);
%NeverOptimizeFunction(promiseExecutor);

function optimizeForConstructStub(f) {
  if (%IsMaglevEnabled()) {
    %OptimizeMaglevOnNextCall(f);
  } else {
    %OptimizeFunctionOnNextCall(f);
  }
}

function optimizeCase1() {
  %PrepareFunctionForOptimization(helper);
  %PrepareFunctionForOptimization(Derived);
  %PrepareFunctionForOptimization(outerWithCtor);
  for (let i = 0; i < 10; ++i) outerWithCtor(5);
  %OptimizeFunctionOnNextCall(outerWithCtor);
  outerWithCtor(5);
}

function optimizeCase2() {
  %PrepareFunctionForOptimization(extraHelper);
  %PrepareFunctionForOptimization(outerWithExtraArgs);
  for (let i = 0; i < 10; ++i) outerWithExtraArgs(5);
  %OptimizeFunctionOnNextCall(outerWithExtraArgs);
  outerWithExtraArgs(5);
}

function optimizeCase3() {
  %PrepareFunctionForOptimization(ctorHelper);
  %PrepareFunctionForOptimization(OuterCtor);
  for (let i = 0; i < 10; ++i) new OuterCtor(5);
  %OptimizeFunctionOnNextCall(OuterCtor);
  new OuterCtor(5);
}

function optimizeCase4() {
  %PrepareFunctionForOptimization(outerCallingNonInlinedDerived);
  for (let i = 0; i < 10; ++i) outerCallingNonInlinedDerived(5);
  optimizeForConstructStub(outerCallingNonInlinedDerived);
  outerCallingNonInlinedDerived(5);
}

function optimizeCase5() {
  %PrepareFunctionForOptimization(outerCallingNonInlinedPlain);
  for (let i = 0; i < 10; ++i) outerCallingNonInlinedPlain(5);
  optimizeForConstructStub(outerCallingNonInlinedPlain);
  outerCallingNonInlinedPlain(5);
}

function optimizeCase6() {
  %PrepareFunctionForOptimization(optCtorHelper);
  %PrepareFunctionForOptimization(NonInlinedOptPlain);
  %PrepareFunctionForOptimization(outerCallingNonInlinedOptPlain);
  for (let i = 0; i < 10; ++i) outerCallingNonInlinedOptPlain(5);
  %OptimizeFunctionOnNextCall(NonInlinedOptPlain);
  new NonInlinedOptPlain(5, false);
  optimizeForConstructStub(outerCallingNonInlinedOptPlain);
  outerCallingNonInlinedOptPlain(5);
}

function optimizeCase7() {
  %PrepareFunctionForOptimization(outerPromise);
  for (let i = 0; i < 10; ++i) outerPromise();
  %OptimizeFunctionOnNextCall(outerPromise);
  outerPromise();
}

function optimizeCase8() {
  %PrepareFunctionForOptimization(plainHelper);
  %PrepareFunctionForOptimization(InlinedPlain);
  %PrepareFunctionForOptimization(outerWithInlinedPlain);
  for (let i = 0; i < 10; ++i) outerWithInlinedPlain(5);
  %OptimizeFunctionOnNextCall(outerWithInlinedPlain);
  outerWithInlinedPlain(5);
}
`, 0, 0, 'test.js');

(async () => {
  await Protocol.Debugger.enable();

  // Checks OptimizationStatus bits (see src/runtime/runtime.h):
  // kNeverOptimize (1<<1), kMaybeDeopted (1<<2), kOptimized (1<<3),
  // kLiteMode (1<<12), kOptimizeOnNextCallOptimizesToMaglev (1<<19),
  // kOptimizeMaglevOptimizesToTurbofan (1<<20).
  async function verifyOptimized(fnName, phase, useConstructStubTier = false) {
    const res = await Protocol.Runtime.evaluate({
      expression: `(() => {
        const status = %GetOptimizationStatus(${fnName});
        const kSkipMask = (1 << 1) | (1 << 2) | (1 << 12);
        if ((status & kSkipMask) !== 0) return '';
        if (${useConstructStubTier} && %IsMaglevEnabled()) {
          if ((status & (1 << 20)) !== 0 && !%IsTurbofanEnabled()) return '';
        } else {
          const usesMaglev = (status & (1 << 19)) !== 0;
          if (usesMaglev ? !%IsMaglevEnabled() : !%IsTurbofanEnabled()) {
            return '';
          }
        }
        return (status & (1 << 3)) !== 0
            ? ''
            : 'Expected ${fnName} to be optimized (${phase})';
      })()`
    });
    if (res.result.exceptionDetails) {
      InspectorTest.log(`Unexpected exception checking ${fnName} (${phase}):`);
      InspectorTest.logMessage(res.result.exceptionDetails);
    } else if (res.result.result.value) {
      InspectorTest.log(`FAIL: ${res.result.result.value}`);
    }
  }

  async function runAndPause(expr) {
    await Protocol.Runtime.evaluate(
        {expression: 'state.log.length = 0; state.shouldBreak = true;'});
    return await InspectorTest.evaluateAndWaitForPause(expr);
  }

  async function logResultAndTrace(evaluatePromise) {
    const {result: {result: {value}}} = await evaluatePromise;
    const {result: {result: {value: trace}}} =
        await Protocol.Runtime.evaluate({expression: 'state.log.join(",")'});
    InspectorTest.log(`Result: ${value}`);
    InspectorTest.log(`Called functions: ${trace}`);
  }

  InspectorTest.log('Case 1: Inlined derived constructor and inlined callee.');
  {
    await Protocol.Runtime.evaluate({expression: 'optimizeCase1();'});
    await verifyOptimized('outerWithCtor', 'before pause');
    const {callFrames, evaluatePromise} = await runAndPause('outerWithCtor(5)');
    await verifyOptimized('outerWithCtor', 'after pause');

    // Derived (index 2) is an inlined constructor and must not be restartable.
    await InspectorTest.restartFrameAndWaitForPause(
        callFrames, 2, /*quitOnFailure=*/ false);

    // Restarting helper (index 1) must restart helper, not Derived.
    await InspectorTest.restartFrameAndWaitForPause(callFrames, 1);

    await Protocol.Debugger.resume();
    await logResultAndTrace(evaluatePromise);
  }

  InspectorTest.log('');
  InspectorTest.log('Case 2: Inlined callee with extra arguments.');
  {
    await Protocol.Runtime.evaluate({expression: 'optimizeCase2();'});
    await verifyOptimized('outerWithExtraArgs', 'before pause');
    const {callFrames, evaluatePromise} =
        await runAndPause('outerWithExtraArgs(5)');
    await verifyOptimized('outerWithExtraArgs', 'after pause');

    // Restarting extraHelper (index 1) must skip kInlinedExtraArguments and
    // preserve arguments.length and extra argument values.
    await InspectorTest.restartFrameAndWaitForPause(callFrames, 1);

    await Protocol.Debugger.resume();
    await logResultAndTrace(evaluatePromise);
  }

  InspectorTest.log('');
  InspectorTest.log(
      'Case 3: Outermost optimized constructor with inlined callee.');
  {
    await Protocol.Runtime.evaluate({expression: 'optimizeCase3();'});
    await verifyOptimized('OuterCtor', 'before pause');
    const {callFrames, evaluatePromise} =
        await runAndPause('new OuterCtor(5).get()');
    await verifyOptimized('OuterCtor', 'after pause');

    // OuterCtor (index 2) is the outermost constructor and must fail to
    // restart.
    await InspectorTest.restartFrameAndWaitForPause(
        callFrames, 2, /*quitOnFailure=*/ false);

    // Restarting inlined ctorHelper (index 1) inside OuterCtor must succeed.
    await InspectorTest.restartFrameAndWaitForPause(callFrames, 1);

    await Protocol.Debugger.resume();
    await logResultAndTrace(evaluatePromise);
  }

  InspectorTest.log('');
  InspectorTest.log(
      'Case 4: Optimized caller calling non-inlined derived constructor.');
  {
    await Protocol.Runtime.evaluate({expression: 'optimizeCase4();'});
    await verifyOptimized(
        'outerCallingNonInlinedDerived', 'before pause',
        /*useConstructStubTier=*/ true);
    const {callFrames, evaluatePromise} =
        await runAndPause('outerCallingNonInlinedDerived(5)');
    await verifyOptimized(
        'outerCallingNonInlinedDerived', 'after pause',
        /*useConstructStubTier=*/ true);

    // NonInlinedDerived (index 1) must report canBeRestarted = false and fail.
    await InspectorTest.restartFrameAndWaitForPause(
        callFrames, 1, /*quitOnFailure=*/ false);

    await Protocol.Debugger.resume();
    await logResultAndTrace(evaluatePromise);
  }

  InspectorTest.log('');
  InspectorTest.log(
      'Case 5: Optimized caller calling non-inlined ordinary constructor.');
  {
    await Protocol.Runtime.evaluate({expression: 'optimizeCase5();'});
    await verifyOptimized(
        'outerCallingNonInlinedPlain', 'before pause',
        /*useConstructStubTier=*/ true);
    const {callFrames, evaluatePromise} =
        await runAndPause('outerCallingNonInlinedPlain(5)');
    await verifyOptimized(
        'outerCallingNonInlinedPlain', 'after pause',
        /*useConstructStubTier=*/ true);

    // NonInlinedPlain (index 1) must report canBeRestarted = false and fail.
    await InspectorTest.restartFrameAndWaitForPause(
        callFrames, 1, /*quitOnFailure=*/ false);

    // outerCallingNonInlinedPlain (index 2) can still be restarted cleanly.
    await InspectorTest.restartFrameAndWaitForPause(callFrames, 2);

    await Protocol.Debugger.resume();
    await logResultAndTrace(evaluatePromise);
  }

  InspectorTest.log('');
  InspectorTest.log(
      'Case 6: Optimized caller calling non-inlined optimized constructor with inlined callee.');
  {
    await Protocol.Runtime.evaluate({expression: 'optimizeCase6();'});
    await verifyOptimized(
        'outerCallingNonInlinedOptPlain', 'before pause',
        /*useConstructStubTier=*/ true);
    await verifyOptimized('NonInlinedOptPlain', 'before pause');
    const {callFrames, evaluatePromise} =
        await runAndPause('outerCallingNonInlinedOptPlain(5)');
    await verifyOptimized(
        'outerCallingNonInlinedOptPlain', 'after pause',
        /*useConstructStubTier=*/ true);
    await verifyOptimized('NonInlinedOptPlain', 'after pause');

    // NonInlinedOptPlain (index 2) must fail to restart.
    await InspectorTest.restartFrameAndWaitForPause(
        callFrames, 2, /*quitOnFailure=*/ false);

    // Restarting inlined optCtorHelper (index 1) inside NonInlinedOptPlain
    // must succeed without deoptimizing outerCallingNonInlinedOptPlain.
    await InspectorTest.restartFrameAndWaitForPause(callFrames, 1);
    await verifyOptimized(
        'outerCallingNonInlinedOptPlain', 'after restart',
        /*useConstructStubTier=*/ true);

    await Protocol.Debugger.resume();
    await logResultAndTrace(evaluatePromise);
  }

  InspectorTest.log('');
  InspectorTest.log(
      'Case 7: Optimized caller invoking new Promise(executor) keeps executor restartable.');
  {
    await Protocol.Runtime.evaluate({expression: 'optimizeCase7();'});
    await verifyOptimized('outerPromise', 'before pause');
    const {callFrames, evaluatePromise} = await runAndPause('outerPromise()');
    await verifyOptimized('outerPromise', 'after pause');

    // promiseExecutor (index 1) is called inside new Promise(...) and must
    // remain restartable.
    await InspectorTest.restartFrameAndWaitForPause(callFrames, 1);

    await Protocol.Debugger.resume();
    await logResultAndTrace(evaluatePromise);
  }

  InspectorTest.log('');
  InspectorTest.log(
      'Case 8: Inlined ordinary constructor and inlined callee.');
  {
    await Protocol.Runtime.evaluate({expression: 'optimizeCase8();'});
    await verifyOptimized('outerWithInlinedPlain', 'before pause');
    const {callFrames, evaluatePromise} =
        await runAndPause('outerWithInlinedPlain(5)');
    await verifyOptimized('outerWithInlinedPlain', 'after pause');

    // InlinedPlain (index 2) is an inlined ordinary constructor (not a class
    // constructor) and must report canBeRestarted = false and fail to restart.
    await InspectorTest.restartFrameAndWaitForPause(
        callFrames, 2, /*quitOnFailure=*/ false);

    // Restarting plainHelper (index 1) must restart plainHelper, not
    // InlinedPlain.
    await InspectorTest.restartFrameAndWaitForPause(callFrames, 1);

    await Protocol.Debugger.resume();
    await logResultAndTrace(evaluatePromise);
  }

  InspectorTest.completeTest();
})();

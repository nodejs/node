// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev-non-eager-inlining
// Flags: --maglev-verify-dominance

// 1. Folded CheckSmi in a non-eagerly inlined callee (with under-applied
// InlinedArgumentsDeoptFrame) must not retain dead pure values in the caller's
// DeoptFrame once all deopting nodes in the callee fold away.
function makeFalse(pad1, pad2) {
  return 1 === 2;
}
%DisableEagerInlining(makeFalse);

function checkConstArg(v, pad1, pad2) {
  return v | 0;
}
%DisableEagerInlining(checkConstArg);

function testFoldedInlinedChecks(a, b) {
  const cond = makeFalse(1);
  const deadPure = (a | 0) ^ (b | 0);
  const res = checkConstArg(7);
  if (cond) return deadPure;
  return res;
}

%PrepareFunctionForOptimization(makeFalse);
%PrepareFunctionForOptimization(checkConstArg);
%PrepareFunctionForOptimization(testFoldedInlinedChecks);
assertEquals(7, testFoldedInlinedChecks(1, 2));
assertEquals(7, testFoldedInlinedChecks(2, 3));
%OptimizeFunctionOnNextCall(testFoldedInlinedChecks);
assertEquals(7, testFoldedInlinedChecks(3, 4));

// 2. Eagerly inlining a zero-deopt method on a fast object literal receiver
// must not force the receiver allocation to stay materialized when no live
// deopt frame or IR consumer references it.
Object.defineProperty(Object.prototype, 'myConstForDeoptTest', {
  value() {
    return 42;
  },
  configurable: true,
});

function testEagerZeroDeoptMethod() {
  const p = {x: 1};
  return p.myConstForDeoptTest();
}

%PrepareFunctionForOptimization(Object.prototype.myConstForDeoptTest);
%PrepareFunctionForOptimization(testEagerZeroDeoptMethod);
assertEquals(42, testEagerZeroDeoptMethod());
assertEquals(42, testEagerZeroDeoptMethod());
%OptimizeFunctionOnNextCall(testEagerZeroDeoptMethod);
assertEquals(42, testEagerZeroDeoptMethod());
delete Object.prototype.myConstForDeoptTest;

// 3. Detached Identity chains across non-eager inlining, Phi untagging, and
// loop checkpoint release.
function forwardIdentity(v, pad1, pad2) {
  return v;
}
%DisableEagerInlining(forwardIdentity);

function consumeValue(v, extra) {
  if (extra === 999) return v;
  return v + 1;
}
%DisableEagerInlining(consumeValue);

function testDetachedIdentityAndLoopCheckpoints(n, extra) {
  let acc = 0;
  for (let i = 0; i < n; i++) {
    const id = forwardIdentity(i, 1);
    acc += consumeValue(id, extra);
  }
  return acc;
}

%PrepareFunctionForOptimization(forwardIdentity);
%PrepareFunctionForOptimization(consumeValue);
%PrepareFunctionForOptimization(testDetachedIdentityAndLoopCheckpoints);
assertEquals(6, testDetachedIdentityAndLoopCheckpoints(3, 0));
assertEquals(10, testDetachedIdentityAndLoopCheckpoints(4, 0));
%OptimizeFunctionOnNextCall(testDetachedIdentityAndLoopCheckpoints);
assertEquals(15, testDetachedIdentityAndLoopCheckpoints(5, 0));
// Trigger eager deopt inside consumeValue (`CheckedSmiUntag(extra)`) using the
// unwrapped deopt frame holding `id`.
assertEquals(15, testDetachedIdentityAndLoopCheckpoints(5, 0.5));

// 4. Loop whose backedge is emitted during graph building and then becomes
// unreachable after non-eager inlining folds the break condition
// (`TurnLoopIntoRegularBlock`).
function isZeroFlag(flag) {
  return flag === 0;
}
%DisableEagerInlining(isZeroFlag);

function loopWithFoldableBreak(flag, step) {
  let acc = step & 3;
  let i = 0;
  while (i < 2) {
    if (isZeroFlag(flag)) {
      break;
    }
    acc = (acc + step) | 0;
    i = (i + 1) | 0;
  }
  return acc;
}
%DisableEagerInlining(loopWithFoldableBreak);

function testTurnLoopIntoRegularBlock(x) {
  return loopWithFoldableBreak(0, x & 7);
}

%PrepareFunctionForOptimization(isZeroFlag);
%PrepareFunctionForOptimization(loopWithFoldableBreak);
%PrepareFunctionForOptimization(testTurnLoopIntoRegularBlock);
assertEquals(6, loopWithFoldableBreak(1, 2));
assertEquals(2, loopWithFoldableBreak(0, 2));
assertEquals(1, testTurnLoopIntoRegularBlock(1));
assertEquals(2, testTurnLoopIntoRegularBlock(2));
%OptimizeFunctionOnNextCall(testTurnLoopIntoRegularBlock);
assertEquals(3, testTurnLoopIntoRegularBlock(3));

// 5. ConstructInvokeStubDeoptFrame and BuiltinContinuationDeoptFrame liveness
// when inner operations fold or survive.
class BaseBox {
  constructor(v) {
    this.v = (v | 0) + 1;
  }
}

let boxAcc = 0;
function addBoxCallback(elem) {
  const box = new BaseBox(elem & 7);
  boxAcc = (boxAcc + box.v) | 0;
}

function testConstructAndContinuationFrames(arr) {
  boxAcc = 0;
  arr.forEach(addBoxCallback);
  return boxAcc;
}

%PrepareFunctionForOptimization(BaseBox);
%PrepareFunctionForOptimization(addBoxCallback);
%PrepareFunctionForOptimization(testConstructAndContinuationFrames);
assertEquals(9, testConstructAndContinuationFrames([1, 2, 3]));
assertEquals(12, testConstructAndContinuationFrames([2, 3, 4]));
%OptimizeFunctionOnNextCall(testConstructAndContinuationFrames);
assertEquals(15, testConstructAndContinuationFrames([3, 4, 5]));

// 6. Truncated bitwise identity (`live | 0` from truncated Float64 0.5) stored
// in a dead/elided path must unwrap cleanly while keeping `live` marked used.
function halfFloat() {
  return 0.5;
}
%DisableEagerInlining(halfFloat);

function testDetachedIdentityFromTruncation(a, b) {
  const live = (a | 0) ^ (b | 0);
  const zeroMask = halfFloat();
  const viaIdentity = live | zeroMask;
  const deadObj = {f: viaIdentity};
  return live + (deadObj ? 0 : 1);
}

%PrepareFunctionForOptimization(halfFloat);
%PrepareFunctionForOptimization(testDetachedIdentityFromTruncation);
assertEquals(3, testDetachedIdentityFromTruncation(1, 2));
assertEquals(7, testDetachedIdentityFromTruncation(3, 4));
%OptimizeFunctionOnNextCall(testDetachedIdentityFromTruncation);
assertEquals(1, testDetachedIdentityFromTruncation(5, 4));

// 7. Lazy deopt frame whose `receiver` unwraps from a non-eagerly inlined call
// (`Identity(Allocation)`) with zero IR uses must still force that
// receiver allocation to escape so stack inspection / lazy deopt materializes
// it.
function makeReceiverObj() {
  return {tag: 77};
}
%DisableEagerInlining(makeReceiverObj);

function leafTriggerLazyDeopt(doDeopt) {
  if (doDeopt) {
    %DeoptimizeFunction(testMaterializedReceiverUnwrappedFromInlinedCall);
  }
  return 10;
}
%NeverOptimizeFunction(leafTriggerLazyDeopt);

function middleWithUnusedReceiver(doDeopt) {
  const r = leafTriggerLazyDeopt(doDeopt);
  if (doDeopt) {
    return this.tag + r;
  }
  return r;
}

function testMaterializedReceiverUnwrappedFromInlinedCall(doDeopt) {
  const recv = makeReceiverObj();
  return middleWithUnusedReceiver.call(recv, doDeopt);
}

%PrepareFunctionForOptimization(makeReceiverObj);
%PrepareFunctionForOptimization(middleWithUnusedReceiver);
%PrepareFunctionForOptimization(
    testMaterializedReceiverUnwrappedFromInlinedCall);
assertEquals(10, testMaterializedReceiverUnwrappedFromInlinedCall(false));
assertEquals(10, testMaterializedReceiverUnwrappedFromInlinedCall(false));
%OptimizeFunctionOnNextCall(testMaterializedReceiverUnwrappedFromInlinedCall);
assertEquals(10, testMaterializedReceiverUnwrappedFromInlinedCall(false));
assertEquals(87, testMaterializedReceiverUnwrappedFromInlinedCall(true));

// 8. Exception phi sources revealed as Identity(Allocation) only after
// non-eager inlining: unwrapping the throwing call's lazy deopt frame slot must
// force the allocation to escape because the catch block's exception phi reads
// materialized values from those frame slots.
function makeCaughtObj(x, pad1, pad2) {
  return {x: 7};
}
%DisableEagerInlining(makeCaughtObj);

function maybeThrowForCatch(shouldThrow) {
  if (shouldThrow) throw 1;
}
%NeverOptimizeFunction(maybeThrowForCatch);

function testExceptionPhiUnwrappedAllocation(mode) {
  let o = makeCaughtObj(42);
  try {
    maybeThrowForCatch(mode === 1);
    o = makeCaughtObj(43);
    maybeThrowForCatch(mode === 2);
  } catch (e) {
    return o;
  }
  return 0;
}

%PrepareFunctionForOptimization(makeCaughtObj);
%PrepareFunctionForOptimization(testExceptionPhiUnwrappedAllocation);
assertEquals(0, testExceptionPhiUnwrappedAllocation(0));
assertEquals(7, testExceptionPhiUnwrappedAllocation(1).x);
assertEquals(7, testExceptionPhiUnwrappedAllocation(2).x);
%OptimizeFunctionOnNextCall(testExceptionPhiUnwrappedAllocation);
assertEquals(0, testExceptionPhiUnwrappedAllocation(0));
assertEquals(7, testExceptionPhiUnwrappedAllocation(1).x);
assertEquals(7, testExceptionPhiUnwrappedAllocation(2).x);

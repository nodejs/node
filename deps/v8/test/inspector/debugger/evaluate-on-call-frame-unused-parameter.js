// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Checks the arguments object of frames with unused parameters.');

contextGroup.addScript(`
const state = { shouldBreak: false };

function breaker() {
  if (state.shouldBreak) {
    state.shouldBreak = false;
    debugger;
  }
}
%NeverOptimizeFunction(breaker);

// Non-inlined strict callee that never reads its first parameter.
function calleeFrame(unused, flag) {
  'use strict';
  if (flag && state.shouldBreak) {
    state.shouldBreak = false;
    debugger;
  }
}
%NeverOptimizeFunction(calleeFrame);

function callerFrame() {
  calleeFrame(42, true);
}

// Inlined strict callee that never reads its first parameter.
function calleeInlined(unused, flag) {
  'use strict';
  if (flag) breaker();
}

function callerInlined() {
  calleeInlined(42, true);
}

function optimize(f, maglev) {
  %PrepareFunctionForOptimization(f);
  for (let i = 0; i < 5; ++i) f();
  if (maglev && %IsMaglevEnabled()) {
    %OptimizeMaglevOnNextCall(f);
  } else {
    %OptimizeFunctionOnNextCall(f);
  }
  f();
}
`, 0, 0, 'test.js');

// arguments[0] is either the real value (42) or undefined, depending on
// whether the caller elided the unused parameter.
const kExpression =
    '["undefined", "number"].includes(typeof arguments[0]) + ":" + ' +
    '(arguments[0] === undefined || arguments[0] === 42) + ":" + arguments[1]';

async function check(description, setup, call, frameIndex) {
  InspectorTest.log(description);
  await Protocol.Runtime.evaluate({expression: setup});
  await Protocol.Runtime.evaluate({expression: 'state.shouldBreak = true'});
  const evaluatePromise = Protocol.Runtime.evaluate({expression: call});
  const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
  const {result} = await Protocol.Debugger.evaluateOnCallFrame({
    callFrameId: callFrames[frameIndex].callFrameId,
    expression: kExpression,
  });
  if (result.exceptionDetails) {
    InspectorTest.logMessage(result.exceptionDetails);
  } else {
    InspectorTest.log(`  ${callFrames[frameIndex].functionName}: ` +
                      result.result.value);
  }
  await Protocol.Debugger.resume();
  await evaluatePromise;
}

(async () => {
  await Protocol.Debugger.enable();

  await check(
      'Maglev caller, non-inlined callee:',
      'optimize(callerFrame, true)', 'callerFrame()', 0);
  await check(
      'TurboFan caller, non-inlined callee:',
      'optimize(callerFrame, false)', 'callerFrame()', 0);
  await check(
      'Maglev caller, inlined callee:',
      'optimize(callerInlined, true)', 'callerInlined()', 1);
  await check(
      'TurboFan caller, inlined callee:',
      'optimize(callerInlined, false)', 'callerInlined()', 1);

  InspectorTest.completeTest();
})();

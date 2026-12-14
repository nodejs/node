// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

let {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests Debugger.stepOut when an exception is thrown before returning.');

const source = `
function thrower() {
  debugger;
  throw new Error('boom');
}

function stepOutToCallerCatch() {
  try {
    thrower();
  } catch (e) {
    let caught = e.message;
    return caught;
  }
}

function throwCaughtLocally() {
  try {
    debugger;
    throw new Error('local');
  } catch (e) {
    let localCatch = e.message;
  }
  let afterCatch = 1;
  return afterCatch;
}

function stepOutOverLocalCatch() {
  throwCaughtLocally();
  let afterCall = 2;
  return afterCall;
}

function throwThroughFinally() {
  try {
    debugger;
    throw new Error('finally');
  } finally {
    globalThis.finallyRan = true;
  }
}

function stepOutThroughFinallyToCallerCatch() {
  try {
    throwThroughFinally();
  } catch (e) {
    let caughtFromFinally = e.message;
    return caughtFromFinally;
  }
}
`;

session.setupScriptMap();
contextGroup.addScript(source, 0, 0, 'test.js');

async function testStepOutFromDebugger(expression) {
  InspectorTest.log(`Running ${expression}:`);
  const evalPromise = Protocol.Runtime.evaluate({expression});
  const p1 = await Protocol.Debugger.oncePaused();
  InspectorTest.log(`Paused in ${p1.params.callFrames[0].functionName}:`);
  await session.logSourceLocation(p1.params.callFrames[0].location);

  Protocol.Debugger.stepOut();
  const p2 = await Protocol.Debugger.oncePaused();
  InspectorTest.log(
      `Paused after stepOut in ${p2.params.callFrames[0].functionName}:`);
  await session.logSourceLocation(p2.params.callFrames[0].location);

  await Protocol.Debugger.resume();
  await evalPromise;
}

(async () => {
  await Protocol.Debugger.enable();
  await testStepOutFromDebugger('stepOutToCallerCatch()');
  await testStepOutFromDebugger('stepOutOverLocalCatch()');
  await testStepOutFromDebugger('stepOutThroughFinallyToCallerCatch()');
  InspectorTest.completeTest();
})();

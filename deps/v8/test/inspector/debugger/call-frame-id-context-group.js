// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

InspectorTest.log(
    'Checks that call frame ids only resolve to frames in the session\'s ' +
    'context group.');

const contextGroup1 = new InspectorTest.ContextGroup();
const session1 = contextGroup1.connect();
const contextGroup2 = new InspectorTest.ContextGroup();
const session2 = contextGroup2.connect(/* isFullyTrusted */ false);

// The nested message loop emulates a Blink nested message loop (such as
// window.alert()), which puts frames of both context groups on the stack when
// context group 2 pauses.
const group1Source = `
function outer() {
  let secret = 'group 1';
  console.log('entering nested message loop');
  inspector.runNestedMessageLoop();
  return secret;
}

function local() {
  let secret = 'group 1';
  debugger;
  return secret;
}`;
contextGroup1.addScript(group1Source);

const group2Source = `
function inner() {
  let value = 'group 2';
  debugger;
  return value;
}`;
contextGroup2.addScript(group2Source);

function logResponse(label, response) {
  if (response.error) {
    InspectorTest.log(`${label}: error: ${response.error.message}`);
  } else if (response.result.scopeChain) {
    const types = response.result.scopeChain.map(scope => scope.type);
    InspectorTest.log(`${label}: scopes: ${types.join(', ')}`);
  } else if (response.result.result) {
    InspectorTest.log(`${label}: value: ${response.result.result.value}`);
  } else {
    InspectorTest.log(`${label}: success`);
  }
}

async function runCallFrameCommands(Protocol, label, callFrameId, name) {
  logResponse(
      `${label} getScopeChain`,
      await Protocol.Debugger.getScopeChain({callFrameId}));
  logResponse(
      `${label} evaluateOnCallFrame`,
      await Protocol.Debugger.evaluateOnCallFrame(
          {callFrameId, expression: name, returnByValue: true}));
  logResponse(
      `${label} setVariableValue`, await Protocol.Debugger.setVariableValue({
        callFrameId,
        scopeNumber: 0,
        variableName: name,
        newValue: {value: `changed by ${label}`},
      }));
}

InspectorTest.runAsyncTestSuite([
  async function testSameContextGroupCallFrameIds() {
    const {Protocol} = session1;
    await Protocol.Debugger.enable();
    const localResult =
        Protocol.Runtime.evaluate({expression: 'local()', returnByValue: true});
    let {params: {callFrames}} = await Protocol.Debugger.oncePaused();
    const callFrameId = callFrames[0].callFrameId;
    logResponse(
        'group 1 restartFrame',
        await Protocol.Debugger.restartFrame({callFrameId, mode: 'StepInto'}));
    ({params: {callFrames}} = await Protocol.Debugger.oncePaused());
    InspectorTest.log(`Paused in ${callFrames[0].functionName} after restart`);
    Protocol.Debugger.resume();
    ({params: {callFrames}} = await Protocol.Debugger.oncePaused());
    await runCallFrameCommands(
        Protocol, 'group 1', callFrames[0].callFrameId, 'secret');
    await Protocol.Debugger.resume();
    logResponse('local() returned', await localResult);
    await Protocol.Debugger.disable();
  },

  async function testCrossContextGroupCallFrameIds() {
    await session1.Protocol.Runtime.enable();
    await session2.Protocol.Debugger.enable();

    const entered = session1.Protocol.Runtime.onceConsoleAPICalled();
    const outerResult = session1.Protocol.Runtime.evaluate(
        {expression: 'outer()', returnByValue: true});
    await entered;

    // Processed inside the nested message loop of context group 1.
    const innerResult = session2.Protocol.Runtime.evaluate(
        {expression: 'inner()', returnByValue: true});
    const {params: {callFrames}} =
        await session2.Protocol.Debugger.oncePaused();
    InspectorTest.log(
        'Paused in context group 2 with frames: ' +
        callFrames.map(frame => frame.functionName || '(anonymous)')
            .join(', '));

    const innerId = callFrames[0].callFrameId;
    const outerOrdinal =
        callFrames.findIndex(frame => frame.functionName === 'outer');
    const outerId = callFrames[outerOrdinal].callFrameId;
    // Forge a call frame id with a context id from context group 2 and the
    // ordinal of the frame in context group 1.
    const forgedId = innerId.replace(/\.\d+$/, `.${outerOrdinal}`);

    await runCallFrameCommands(session2.Protocol, 'group 2', innerId, 'value');
    // The frame below the top frame also belongs to context group 2.
    const ownFrameId = callFrames[1].callFrameId;
    logResponse(
        'group 2 (frame 1) getScopeChain',
        await session2.Protocol.Debugger.getScopeChain(
            {callFrameId: ownFrameId}));
    logResponse(
        'group 2 (frame 1) evaluateOnCallFrame',
        await session2.Protocol.Debugger.evaluateOnCallFrame({
          callFrameId: ownFrameId,
          expression: 'typeof inner',
          returnByValue: true,
        }));
    await runCallFrameCommands(
        session2.Protocol, 'group 2 (listed id)', outerId, 'secret');
    await runCallFrameCommands(
        session2.Protocol, 'group 2 (forged id)', forgedId, 'secret');
    logResponse(
        'group 2 (forged id) restartFrame',
        await session2.Protocol.Debugger.restartFrame(
            {callFrameId: forgedId, mode: 'StepInto'}));

    await session2.Protocol.Debugger.resume();
    logResponse('inner() returned', await innerResult);
    session1.Protocol.Runtime.runIfWaitingForDebugger();
    logResponse('outer() returned', await outerResult);
    await session2.Protocol.Debugger.disable();
  },
]);

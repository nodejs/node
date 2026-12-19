// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-gc --no-baseline-batch-compilation

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests breakpoints, stepInto, and DiscardAllBaselineCode in ' +
    'Sparkplug closures after GC.');

const source = `
function outerBreakpoint(n) {
  function innerBreakpoint(x) {
    return x + 1;
  }
  let res = 0;
  for (let i = 0; i < n; i++) {
    res += innerBreakpoint(i);
  }
  return res;
}

function outerStepInto(warm) {
  function innerStepInto(x) {
    return x + 1;
  }
  if (warm) {
    let res = 0;
    for (let i = 0; i < 10; i++) {
      res += innerStepInto(i);
    }
    return res;
  }
  debugger;
  return innerStepInto(1);
}

function outerDiscardAll(n) {
  function innerDiscardAll(x) {
    return x + 1;
  }
  let res = 0;
  for (let i = 0; i < n; i++) {
    res += innerDiscardAll(i);
  }
  return res;
}
`;

contextGroup.addScript(source, 0, 0, 'test.js');

async function evaluateChecked(expression) {
  const res = await Protocol.Runtime.evaluate({expression});
  if (res.result && res.result.exceptionDetails) {
    InspectorTest.log(
        `Unexpected exception in ${expression}: ` +
        JSON.stringify(res.result.exceptionDetails));
  }
  return res;
}

InspectorTest.runAsyncTestSuite([
  async function setUp() {
    await Protocol.Debugger.enable();
  },

  async function testBreakpointInSparkplugClosureAfterGC() {
    await evaluateChecked('for (let i = 0; i < 5; i++) outerBreakpoint(10);');
    await evaluateChecked('gc();');

    const {result: bpResult} = await Protocol.Debugger.setBreakpointByUrl({
      lineNumber: 3,
      url: 'test.js',
    });
    if (!bpResult || !bpResult.breakpointId) {
      InspectorTest.log('Failed to set breakpoint');
    }

    const pausedFunctions = [];
    Protocol.Debugger.onPaused(async ({params: {callFrames}}) => {
      pausedFunctions.push(callFrames[0].functionName);
      await Protocol.Debugger.resume();
    });

    await evaluateChecked('outerBreakpoint(1);');
    Protocol.Debugger.onPaused(null);

    InspectorTest.log(
        'Breakpoint paused in innerBreakpoint: ' +
        pausedFunctions.includes('innerBreakpoint'));
    await Protocol.Debugger.removeBreakpoint({
      breakpointId: bpResult.breakpointId,
    });
  },

  async function testStepIntoSparkplugClosureAfterGC() {
    await evaluateChecked('for (let i = 0; i < 5; i++) outerStepInto(true);');
    await evaluateChecked('gc();');

    // Set and remove a breakpoint in innerStepInto while none of its closures
    // is alive. This discards its Sparkplug code, and closures created later
    // must not run that code.
    const {result: bpResult} = await Protocol.Debugger.setBreakpointByUrl({
      lineNumber: 14,
      url: 'test.js',
    });
    if (!bpResult || !bpResult.breakpointId) {
      InspectorTest.log('Failed to set temporary breakpoint');
    }
    await Protocol.Debugger.removeBreakpoint({
      breakpointId: bpResult.breakpointId,
    });

    const pausedFunctions = [];
    let stepCount = 0;
    Protocol.Debugger.onPaused(async ({params: {callFrames}}) => {
      pausedFunctions.push(callFrames[0].functionName);
      stepCount++;
      if (stepCount === 1) {
        await Protocol.Debugger.stepOver();
      } else if (stepCount === 2) {
        await Protocol.Debugger.stepInto();
      } else {
        await Protocol.Debugger.resume();
      }
    });

    await evaluateChecked('outerStepInto(false);');
    Protocol.Debugger.onPaused(null);

    InspectorTest.log(
        'stepInto paused in innerStepInto: ' +
        pausedFunctions.includes('innerStepInto'));
  },

  async function testDiscardAllBaselineCodeAfterGC() {
    await evaluateChecked('for (let i = 0; i < 5; i++) outerDiscardAll(10);');
    await evaluateChecked('gc();');

    // A breakpoint on a builtin function can only break at its entry. To
    // prepare for that, V8 discards the Sparkplug code of all functions
    // (Debug::DiscardAllBaselineCode), not only the code of one function.
    const evalPush = await evaluateChecked('Array.prototype.push');
    const objectId = evalPush.result.result.objectId;
    const {result: fnBp} =
        await Protocol.Debugger.setBreakpointOnFunctionCall({objectId});
    if (!fnBp || !fnBp.breakpointId) {
      InspectorTest.log('Failed to set function call breakpoint');
    }
    await Protocol.Debugger.removeBreakpoint({
      breakpointId: fnBp.breakpointId,
    });

    const {result: bpResult} = await Protocol.Debugger.setBreakpointByUrl({
      lineNumber: 29,
      url: 'test.js',
    });
    if (!bpResult || !bpResult.breakpointId) {
      InspectorTest.log('Failed to set breakpoint');
    }

    const pausedFunctions = [];
    Protocol.Debugger.onPaused(async ({params: {callFrames}}) => {
      pausedFunctions.push(callFrames[0].functionName);
      await Protocol.Debugger.resume();
    });

    await evaluateChecked('outerDiscardAll(1);');
    Protocol.Debugger.onPaused(null);

    InspectorTest.log(
        'Breakpoint paused in innerDiscardAll after DiscardAllBaselineCode: ' +
        pausedFunctions.includes('innerDiscardAll'));
    await Protocol.Debugger.removeBreakpoint({
      breakpointId: bpResult.breakpointId,
    });
  },
]);

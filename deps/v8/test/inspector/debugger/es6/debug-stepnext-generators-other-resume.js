// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

let {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests that stepping over a yield only breaks in the stepped generator.');

const source = `function* g1() {
  debugger;  // B0
  yield 1;   // B1
  yield 2;   // B2
  return 3;  // B3 stop
}

function* g2() {
  yield 10;
  yield 20;
  return 30;
}

var i1 = g1();
var i2 = g2();
i1.next();
i2.next();
i2.next();
i1.next();
i2.next();
i1.next();
`;

const detachSource = `function* g3() {
  debugger;  // B0
  yield 1;   // B1
  return 2;
}

var i3 = g3();
i3.next();
`;

function installPauseHandler(source, counter) {
  const lines = source.split('\n');
  Protocol.Debugger.onPaused(async ({params: {callFrames}}) => {
    const line = lines[callFrames[0].location.lineNumber];
    InspectorTest.log('paused at: ' + line.trim());
    if (!RegExp(`B${counter.breaks}`).test(line)) {
      InspectorTest.log(`FAIL: expected B${counter.breaks} in line: ${line}`);
    }
    counter.breaks++;
    if (/stop/.test(line)) {
      await Protocol.Debugger.resume();
    } else {
      await Protocol.Debugger.stepOver();
    }
  });
}

InspectorTest.runAsyncTestSuite([
  async function testResumeOtherGeneratorWhileStepping() {
    await Protocol.Debugger.enable();
    const counter = {breaks: 0};
    installPauseHandler(source, counter);
    contextGroup.addScript(source, 0, 0, 'test.js');
    await InspectorTest.waitForPendingTasks();
    InspectorTest.log('breaks: ' + counter.breaks);
    await Protocol.Debugger.disable();
  },

  async function testDisableWhileSteppingOverYield() {
    await Protocol.Debugger.enable();
    const counter = {breaks: 0};
    installPauseHandler(detachSource, counter);
    // The last step-over leaves i3 suspended at the yield.
    contextGroup.addScript(detachSource, 0, 0, 'detach.js');
    await InspectorTest.waitForPendingTasks();
    InspectorTest.log('breaks: ' + counter.breaks);

    await Protocol.Debugger.disable();
    await Protocol.Debugger.enable();
    Protocol.Debugger.onPaused(() => {
      InspectorTest.log('FAIL: unexpected pause after re-enabling');
      Protocol.Debugger.resume();
    });
    const {result: {result}} =
        await Protocol.Runtime.evaluate({expression: 'i3.next().value'});
    InspectorTest.log('i3.next().value: ' + result.value);
    await Protocol.Debugger.disable();
  }
]);

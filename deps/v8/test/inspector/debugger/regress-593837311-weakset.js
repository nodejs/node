// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --max-old-space-size=16

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests that WeakSet constructor defers OOM breaks until completion on ' +
    'fast array inputs.');

(async function test() {
  await Protocol.Runtime.enable();
  await Protocol.Debugger.enable();

  let oomPauseCount = 0;

  Protocol.Debugger.onPaused(async message => {
    oomPauseCount++;
    InspectorTest.log(`reason: ${message.params.reason}`);
    await Protocol.Debugger.evaluateOnCallFrame({
      callFrameId: message.params.callFrames[0].callFrameId,
      expression: 'arr.length = 0; stop = true;',
    });
    await Protocol.Debugger.resume();
  });

  const oomRes = await Protocol.Runtime.evaluate({
    expression: `
      var arr = new Array(20000);
      for (let i = 0; i < arr.length; i++) arr[i] = {};
      var probe = arr[arr.length - 1];
      var sets = new Array(2000);
      var count = 0;
      var stop = false;
      function makeWeakSet() {
        const ws = new WeakSet(arr);
        return ws;
      }
      while (!stop) {
        const ws = makeWeakSet();
        if (stop) break;
        sets[count++] = ws;
      }
      sets[count - 1].has(probe);
    `,
  });
  InspectorTest.log(
      `oom pause count: ${oomPauseCount}, ` +
      `has probe: ${oomRes.result?.result?.value}, ` +
      `exception: ${Boolean(oomRes.result?.exceptionDetails)}`);

  InspectorTest.completeTest();
})();

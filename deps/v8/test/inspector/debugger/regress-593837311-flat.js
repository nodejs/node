// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --max-old-space-size=16 --no-incremental-marking

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests that Array.prototype.flat defers OOM breaks until completion.');

(async function test() {
  await Protocol.Runtime.enable();
  await Protocol.Debugger.enable();

  let oomPauseCount = 0;
  let pausedFunction = '';
  let outLengthAtPause = -1;

  Protocol.Debugger.onPaused(async message => {
    oomPauseCount++;
    pausedFunction = message.params.callFrames[0].functionName;
    InspectorTest.log(`reason: ${message.params.reason}`);
    const res = await Protocol.Debugger.evaluateOnCallFrame({
      callFrameId: message.params.callFrames[0].callFrameId,
      expression: 'const len = out.length; arr.length = 0; stop = true; len;',
    });
    outLengthAtPause = res.result?.result?.value;
    await Protocol.Debugger.resume();
  });

  const oomRes = await Protocol.Runtime.evaluate({
    expression: `
      var arr = new Array(200);
      for (let i = 0; i < arr.length; i++) {
        arr[i] = new Array(200).fill(i);
      }
      var results = new Array(2000);
      var count = 0;
      var stop = false;
      function doFlat() {
        const out = arr.flat();
        return out;
      }
      while (!stop) {
        results[count++] = doFlat();
      }
      results[count - 1].length;
    `,
  });
  InspectorTest.log(
      `oom pause count: ${oomPauseCount}, ` +
      `paused in: ${pausedFunction}, ` +
      `out length at pause: ${outLengthAtPause}, ` +
      `last length: ${oomRes.result?.result?.value}, ` +
      `exception: ${Boolean(oomRes.result?.exceptionDetails)}`);

  InspectorTest.completeTest();
})();

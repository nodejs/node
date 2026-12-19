// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --max-old-space-size=16 --no-incremental-marking

utils.load('test/mjsunit/wasm/wasm-module-builder.js');

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests that Array.prototype.flat called from Wasm defers OOM breaks.');
session.setupScriptMap();

const builder = new WasmModuleBuilder();
const flatImport = builder.addImport('imp', 'flat', kSig_r_r);
builder.addFunction('doFlat', kSig_r_r)
    .addBody([
      kExprLocalGet, 0,
      kExprCallFunction, flatImport,
      kExprNop,
    ])
    .exportFunc();
const moduleBytes = builder.toArray();

(async function test() {
  await Protocol.Runtime.enable();
  await Protocol.Debugger.enable();

  let oomPauseCount = 0;
  let pausedFunction = '';
  let pausedInWasm = false;

  Protocol.Debugger.onPaused(async message => {
    oomPauseCount++;
    const topFrame = message.params.callFrames[0];
    pausedFunction = topFrame.functionName;
    pausedInWasm = session.getCallFrameUrl(topFrame).startsWith('wasm://');
    InspectorTest.log(`reason: ${message.params.reason}`);
    await Protocol.Runtime.evaluate({
      expression: 'arr.length = 0; stop = true;',
    });
    await Protocol.Debugger.resume();
  });

  const oomRes = await Protocol.Runtime.evaluate({
    expression: `
      var arr = new Array(200);
      for (let i = 0; i < arr.length; i++) {
        arr[i] = new Array(200).fill(i);
      }
      var module = new WebAssembly.Module(new Uint8Array(${
          JSON.stringify(moduleBytes)}));
      var instance = new WebAssembly.Instance(
          module, {imp: {flat: Function.prototype.call.bind(Array.prototype.flat)}});
      var results = new Array(2000);
      var count = 0;
      var stop = false;
      while (!stop) {
        results[count++] = instance.exports.doFlat(arr);
      }
      results[count - 1].length;
    `,
  });
  InspectorTest.log(
      `oom pause count: ${oomPauseCount}, ` +
      `paused in: ${pausedFunction}, ` +
      `wasm: ${pausedInWasm}, ` +
      `last length: ${oomRes.result?.result?.value}, ` +
      `exception: ${Boolean(oomRes.result?.exceptionDetails)}`);

  InspectorTest.completeTest();
})();

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --liftoff --wasm-inlining

utils.load('test/inspector/wasm-inspector-test.js');

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Tests the call frames of a Wasm function inlined into its Wasm caller.');

const builder = new WasmModuleBuilder();
const h = builder.addImport('m', 'h', kSig_v_v);
const g = builder.addFunction('g', kSig_i_i).addBody([
  kExprLocalGet,
  0,
  kExprI32Eqz,
  kExprIf,
  kWasmVoid,
  kExprCallFunction,
  h,
  kExprEnd,
  kExprLocalGet,
  0,
  kExprI32Const,
  3,
  kExprI32Mul,
]);
builder.addFunction('f', kSig_i_i)
    .addBody([
      kExprLocalGet,
      0,
      kExprCallFunction,
      g.index,
      kExprI32Const,
      1,
      kExprI32Add,
    ])
    .exportFunc();

// {h} lets the test enable the debugger while the optimized {f} is on the
// stack. Enabling it earlier would make {f} run in debug code (Liftoff), which
// never inlines.
contextGroup.addScript(`
function h() {
  console.log('enable debugger');
  inspector.runNestedMessageLoop();
  debugger;
}`);

(async () => {
  await Protocol.Runtime.enable();
  await WasmInspectorTest.instantiate(
      builder.toArray(), 'instance', '{m: {h}}');

  // Collect call counts in Liftoff, then compile {f} with TurboFan, which
  // inlines {g} into it.
  await Protocol.Runtime.evaluate({
    expression: `
      instance.exports.f(1);
      %WasmTierUpFunction(instance.exports.f);
    `
  });

  const consolePromise = Protocol.Runtime.onceConsoleAPICalled();
  const evalPromise = Protocol.Runtime.evaluate(
      {expression: 'instance.exports.f(0)', returnByValue: true});
  await consolePromise;
  await Protocol.Debugger.enable();
  const pausedPromise = Protocol.Debugger.oncePaused();
  await Protocol.Runtime.runIfWaitingForDebugger();

  const {params: {callFrames}} = await pausedPromise;
  for (const {functionName, location, functionLocation} of callFrames) {
    if (functionName === '') break;
    InspectorTest.log(`${functionName}: location ${location.lineNumber}:${
        location.columnNumber}, functionLocation ${
        functionLocation.lineNumber}:${functionLocation.columnNumber}`);
  }
  await Protocol.Debugger.resume();

  const {result: {result}} = await evalPromise;
  InspectorTest.log(`f(0) returned ${result.value}`);
  InspectorTest.completeTest();
})();

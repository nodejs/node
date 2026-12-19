// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --wasm-in-js-inlining-body
// Flags: --wasm-in-js-inlining-opt --turbolev --no-maglev

utils.load('test/inspector/wasm-inspector-test.js');

const {session, contextGroup, Protocol} = InspectorTest.start(
    'Regression test for crbug.com/578381963 (FrameSummary kind checks with inlined Wasm).');

const builder = new WasmModuleBuilder();
const struct = builder.addStruct([makeField(kWasmI32, true)]);

builder.addFunction('createStructNull', makeSig([kWasmI32], [kWasmExternRef]))
    .addBody([
      kExprLocalGet,
      0,
      kGCPrefix,
      kExprStructNew,
      struct,
      kGCPrefix,
      kExprExternConvertAny,
    ])
    .exportFunc();

builder.addFunction('getFieldNull', makeSig([kWasmExternRef], [kWasmI32]))
    .addBody([
      kExprLocalGet,
      0,
      kGCPrefix,
      kExprAnyConvertExtern,
      kGCPrefix,
      kExprRefCast,
      struct,
      kGCPrefix,
      kExprStructGet,
      struct,
      0,
    ])
    .exportFunc();

const wasm_bytes = JSON.stringify(builder.toArray());

const source = `
const wasm_bytes = new Uint8Array(${wasm_bytes});
const module = new WebAssembly.Module(wasm_bytes);
const instance = new WebAssembly.Instance(module, {});
const getFieldNull = instance.exports.getFieldNull;

function inner_js(x, y) {
  return getFieldNull(x);
}

function mid_js(x) {
  return inner_js(x, 123);
}

function outer_js(x) {
  return mid_js(x);
}

%PrepareFunctionForOptimization(inner_js);
%PrepareFunctionForOptimization(mid_js);
%PrepareFunctionForOptimization(outer_js);
const s = instance.exports.createStructNull(42);
for (let i = 0; i < 20; ++i) {
  outer_js(s);
}
%OptimizeFunctionOnNextCall(outer_js);
outer_js(s);

globalThis.badProxy = new Proxy(function() {}, { apply: 42 });

function run() {
  try {
    outer_js(null);
  } catch (e) {
    return 'caught';
  }
}
`;

contextGroup.addScript(source, 0, 0, 'test.js');

(async () => {
  await Protocol.Debugger.enable();
  await Protocol.Debugger.setPauseOnExceptions({state: 'all'});

  const evalPromise = Protocol.Runtime.evaluate({expression: 'run()'});
  const pauseMsg = await Protocol.Debugger.oncePaused();
  const topCallFrame = pauseMsg.params.callFrames[0];
  InspectorTest.log(
      `Paused in: ${topCallFrame.functionName || 'wasm'}`);

  const globalObj = await Protocol.Runtime.evaluate({expression: 'globalThis'});
  const objectId = globalObj.result.result.objectId;

  // 1. Accessors::GetLegacyFunctionArguments (both outermost and inlined JS).
  const argsRes = await Protocol.Runtime.evaluate({
    expression: '[outer_js.arguments[0], inner_js.arguments[1]]',
    returnByValue: true,
  });
  InspectorTest.log(`arguments: ${JSON.stringify(argsRes.result.result.value)}`);

  // 2. FrameFunctionIterator::next / MaterializeFunction (Function.caller).
  // Checks both inlined (jsframe_index > 0) and outermost (jsframe_index == 0).
  const callerRes = await Protocol.Runtime.evaluate({
    expression: '[inner_js.caller === mid_js, mid_js.caller === outer_js]',
    returnByValue: true,
  });
  InspectorTest.log(`caller: ${JSON.stringify(callerRes.result.result.value)}`);

  // 3. Compiler::GetFunctionFromEval via direct Runtime.callFunctionOn(eval).
  const evalRes = await Protocol.Runtime.callFunctionOn({
    objectId,
    functionDeclaration: 'eval',
    arguments: [{value: '1 + 1'}],
    returnByValue: true,
  });
  InspectorTest.log(`eval: ${evalRes.result.result.value}`);

  // 4. JsonParser::ReportUnexpectedToken via direct Runtime.callFunctionOn.
  const jsonRes = await Protocol.Runtime.callFunctionOn({
    objectId,
    functionDeclaration: 'JSON.parse',
    arguments: [{value: '{'}],
  });
  InspectorTest.log(`json error: ${jsonRes.result.result.className}`);

  // 5. ComputeLocation via direct Runtime.callFunctionOn on a bad Proxy.
  const proxyRes = await Protocol.Runtime.callFunctionOn({
    objectId,
    functionDeclaration: 'badProxy',
  });
  InspectorTest.log(`proxy error: ${proxyRes.result.result.className}`);

  await Protocol.Debugger.resume();
  const runResult = await evalPromise;
  InspectorTest.log(`Result: ${runResult.result.result.value}`);
  InspectorTest.completeTest();
})();

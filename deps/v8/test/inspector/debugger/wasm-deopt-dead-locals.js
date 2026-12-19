// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc --wasm-deopt --liftoff
// Flags: --wasm-inlining --wasm-inlining-ignore-call-counts
// Flags: --no-jit-fuzzing

utils.load('test/inspector/wasm-inspector-test.js');

let {session, contextGroup, Protocol} = InspectorTest.start(
    'Inspect Liftoff frames created by a Turboshaft deopt with dead locals.');

// A deoptimized frame contains placeholders (`Smi::zero()` / `kZapUint32`) in
// dead locals. This is fine as long as the debugger can never look at them: the
// Liftoff code created for a deopt is never "for debugging", hence the frame is
// not inspectable. This test checks that this holds independent of when wasm
// debugging gets enabled:
// - "in_callee": after the deopt (in the function called by the deoptimized
//   frame),
// - "before_deopt": while the optimized frame is still on the stack, i.e. the
//   deopt itself happens while the module is already in debugging state.

const builder = new WasmModuleBuilder();
const funcRefT = builder.addType(kSig_i_ii);
const struct = builder.addStruct([makeField(kWasmI32, true)]);
const maybe_enter = builder.addImport('m', 'maybe_enter', kSig_v_v);
const pause = builder.addImport('m', 'pause', kSig_v_v);
builder.addFunction('add', funcRefT)
    .addBody([kExprLocalGet, 0, kExprLocalGet, 1, kExprI32Add])
    .exportFunc();
builder.addFunction('mul_pause', funcRefT)
    .addBody([
      kExprCallFunction, pause, kExprLocalGet, 0, kExprLocalGet, 1, kExprI32Mul
    ])
    .exportFunc();
const kA = 0, kTarget = 1, kExtern = 2, kDeadRef = 3, kDeadNullRef = 4,
      kLive = 5, kDeadExtern = 6, kDeadI64 = 7;
builder
    .addFunction(
        'main',
        makeSig(
            [kWasmI32, wasmRefType(funcRefT), kWasmExternRef], [kWasmI32]))
    .addLocals(wasmRefType(struct), 1)
    .addLocals(wasmRefNullType(struct), 2)
    .addLocals(wasmRefType(kWasmExternRef), 1)
    .addLocals(kWasmI64, 1)
    .addBody([
      // Initialize and read the locals which are dead at the call_ref.
      kExprLocalGet, kA, kGCPrefix, kExprStructNew, struct,
      kExprLocalSet, kDeadRef,
      kExprLocalGet, kA, kGCPrefix, kExprStructNew, struct,
      kExprLocalSet, kDeadNullRef,
      kExprLocalGet, kExtern, kExprRefAsNonNull, kExprLocalSet, kDeadExtern,
      kExprLocalGet, kA, kExprI64SConvertI32, kExprLocalSet, kDeadI64,
      kExprLocalGet, kDeadRef, kExprDrop,
      kExprLocalGet, kDeadNullRef, kExprDrop,
      kExprLocalGet, kDeadExtern, kExprDrop,
      kExprLocalGet, kDeadI64, kExprDrop,
      // This local is live across the call_ref.
      kExprLocalGet, kA, kExprI32Const, 1, kExprI32Add,
      kGCPrefix, kExprStructNew, struct,
      kExprLocalSet, kLive,
      kExprCallFunction, maybe_enter,
      kExprLocalGet, kA,
      kExprI32Const, 3,
      kExprLocalGet, kTarget,
      kExprCallRef, funcRefT,
      kExprLocalGet, kLive, kGCPrefix, kExprStructGet, struct, 0,
      kExprI32Add,
    ])
    .exportFunc();

const module_bytes = JSON.stringify(builder.toArray());

contextGroup.addScript(`
var mode = 'none';
var instance;
function maybe_enter() {
  if (mode == 'before_deopt') %WasmEnterDebugging();
}
function pause() {
  if (mode == 'in_callee') %WasmEnterDebugging();
  gc();
  debugger;
  gc();
}
function setup() {
  // The debugger agent is enabled, which puts wasm into debugging state (no
  // optimized code). Leave that state again such that we can tier up.
  %WasmLeaveDebugging();
  let module = new WebAssembly.Module(new Uint8Array(${module_bytes}));
  instance = new WebAssembly.Instance(module, {m: {maybe_enter, pause}});
  let {main, add} = instance.exports;
  let result = main(10, add, {});
  %WasmTierUpFunction(main);
  result += main(10, add, {});
  return result + ' optimized: ' + %IsTurboFanFunction(main);
}
function run(new_mode) {
  mode = new_mode;
  let {main, mul_pause} = instance.exports;
  let result = main(10, mul_pause, {});
  mode = 'none';
  return result + ' optimized: ' + %IsTurboFanFunction(main);
}
//# sourceURL=test.js`);

async function evaluate(expression) {
  const {result} = await Protocol.Runtime.evaluate({expression});
  InspectorTest.log(`${expression} = ${
      result.exceptionDetails ? JSON.stringify(result.exceptionDetails) :
                                result.result.value}`);
}

async function inspectAndResume() {
  const {params: {callFrames}} = await Protocol.Debugger.oncePaused();
  for (const frame of callFrames) {
    if (!frame.functionName.startsWith('$')) {
      InspectorTest.log(
          `- JS frame ${frame.functionName || '<anonymous>'}`);
      continue;
    }
    InspectorTest.log(`- wasm frame ${frame.functionName}`);
    for (const scope of frame.scopeChain) {
      InspectorTest.log(`  scope (${scope.type}):`);
      if (scope.type == 'module') continue;
      const properties = await Protocol.Runtime.getProperties(
          {objectId: scope.object.objectId});
      await WasmInspectorTest.dumpScopeProperties(properties);
    }
    for (const expression of ['$var3', '$var4', '$var5', '$var6', '$var7']) {
      const {result} = await Protocol.Debugger.evaluateOnCallFrame(
          {callFrameId: frame.callFrameId, expression});
      InspectorTest.log(`  ${expression}: ${
          result.exceptionDetails ? 'not available' :
                                    await WasmInspectorTest.getWasmValue(
                                        result.result)}`);
    }
  }
  await Protocol.Debugger.resume();
}

InspectorTest.runAsyncTestSuite([
  async function testEnterDebuggingInCallee() {
    await Protocol.Debugger.enable();
    await evaluate('setup()');
    const result = evaluate(`run('in_callee')`);
    await inspectAndResume();
    await result;
    await Protocol.Debugger.disable();
  },
  async function testEnterDebuggingBeforeDeopt() {
    await Protocol.Debugger.enable();
    await evaluate('setup()');
    const result = evaluate(`run('before_deopt')`);
    await inspectAndResume();
    await result;
    await Protocol.Debugger.disable();
  }
]);

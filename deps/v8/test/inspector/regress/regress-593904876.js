// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

const {session, contextGroup, Protocol} =
    InspectorTest.start('Regression test for crbug.com/593904876.');

contextGroup.addScript(utils.read('test/mjsunit/wasm/wasm-module-builder.js'));

contextGroup.addScript(`
function pause() {
  debugger;
}

// Emit untaken padding (~65 KB in kForDebugging, crossing the 64 KB ARM64
// constant pool threshold when extraNops expand under kForStepping) using a
// single large br_table so compilation stays fast even in slow debug builds.
function emitUntakenPadding(body, impSig, extraNops) {
  const kBrTableCount = 5080;
  body.push(
      kExprI32Const, 0,
      kExprIf, kWasmVoid,
        // Seed ARM64 constant pool with ExternalReference::wasm_code_pointer_table.
        kExprI32Const, 0,
        kExprCallIndirect, impSig, 0,
        kExprI32Const, 0,
        kExprBrTable, ...wasmUnsignedLeb(kBrTableCount));
  for (let i = 0; i <= kBrTableCount; i++) {
    body.push(0);
  }
  body.push(kExprEnd);
  for (let i = 0; i < extraNops; i++) {
    body.push(kExprNop);
  }
}

function runIndirectCase(extraNops) {
  const builder = new WasmModuleBuilder();
  const impSig = builder.addType(kSig_v_v);
  const imp = builder.addImport('imp', 'pause', impSig);
  const calleeSig = builder.addType(makeSig([], [kWasmI64, kWasmI64]));
  const callee = builder.addFunction('callee', calleeSig)
      .addBody([
        kExprCallFunction, imp,
        ...wasmI64Const(0x111111111110n),
        ...wasmI64Const(0x222222222220n),
      ])
      .index;
  builder.addTable(kWasmFuncRef, 2, 2);
  builder.addActiveElementSegment(0, wasmI32Const(0), [imp, callee]);

  const body = [];
  emitUntakenPadding(body, impSig, extraNops);
  body.push(
      kExprI32Const, 1,
      kExprCallIndirect, calleeSig, 0,
      kExprI64Add);

  builder.addFunction('main', makeSig([], [kWasmI64]))
      .addBody(body)
      .exportAs('main');

  const instance = builder.instantiate({imp: {pause}});
  const result = instance.exports.main();
  if (result !== 0x333333333330n) {
    throw new Error('Unexpected indirect result: ' + result.toString(16));
  }
}

function runDirectCase(extraNops) {
  const builder = new WasmModuleBuilder();
  const impSig = builder.addType(kSig_v_v);
  const imp = builder.addImport('imp', 'pause', impSig);
  const directSig = builder.addType(makeSig(
      [kWasmI32, kWasmI32, kWasmI32, kWasmI32,
       kWasmI32, kWasmI32, kWasmI32, kWasmI32],
      [kWasmI32]));
  const callee = builder.addFunction('callee', directSig)
      .addBody([
        kExprCallFunction, imp,
        kExprLocalGet, 0,
        kExprLocalGet, 7,
        kExprI32Add,
      ])
      .index;
  builder.addTable(kWasmFuncRef, 1, 1);
  builder.addActiveElementSegment(0, wasmI32Const(0), [imp]);

  const body = [];
  emitUntakenPadding(body, impSig, extraNops);
  // 8 arguments advance pc_offset during PrepareCall past the call's own
  // breakpoint, so near_call's BlockPoolsScope flushes the constant pool right
  // before the bl instruction.
  for (let a = 0; a < 8; a++) body.push(...wasmI32Const(0x123450 + a));
  body.push(kExprCallFunction, callee);

  builder.addFunction('main', kSig_i_v)
      .addBody(body)
      .exportAs('main');

  const instance = builder.instantiate({imp: {pause}});
  const result = instance.exports.main();
  if (result !== (0x123450 + 0x123457)) {
    throw new Error('Unexpected direct result: ' + result);
  }
}
`);

Protocol.Debugger.onPaused(async message => {
  await Protocol.Debugger.stepOut();
});

InspectorTest.runAsyncTestSuite([
  async function testIndirectCallAcrossPoolEmission() {
    await Protocol.Runtime.enable();
    await Protocol.Debugger.enable();
    // Sweep in 28-byte (7-nop) steps across the 64 KB constant pool boundary to
    // hit the pool emission window in both debug and release builds.
    for (let nops = 56; nops <= 133; nops += 7) {
      const {result: {exceptionDetails}} = await Protocol.Runtime.evaluate({
        expression: `runIndirectCase(${nops})`
      });
      if (exceptionDetails) {
        InspectorTest.log('FAIL indirect nops=' + nops + ': ' +
            JSON.stringify(exceptionDetails));
      }
    }
    InspectorTest.log('indirect ok');
  },

  async function testDirectCallAcrossPoolEmission() {
    for (let nops = 56; nops <= 133; nops += 7) {
      const {result: {exceptionDetails}} = await Protocol.Runtime.evaluate({
        expression: `runDirectCase(${nops})`
      });
      if (exceptionDetails) {
        InspectorTest.log('FAIL direct nops=' + nops + ': ' +
            JSON.stringify(exceptionDetails));
      }
    }
    InspectorTest.log('direct ok');
  },
]);

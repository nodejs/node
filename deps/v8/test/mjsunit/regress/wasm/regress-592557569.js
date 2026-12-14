// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --no-wasm-native-module-cache

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

function getWasmStackFrames(error) {
  let regex = /at ([^ ]+) \(wasm:.*:wasm-function\[\d+\]:0x[0-9a-f]+\)/g;
  return [...error.stack.matchAll(regex)].map(m => m[1]);
}

function assertTrapsWithStack(expected_message, expected_frames, fn) {
  try {
    fn();
    assertUnreachable('expected trap');
  } catch (e) {
    assertInstanceof(e, WebAssembly.RuntimeError);
    assertEquals(expected_message, e.message);
    assertEquals(expected_frames, getWasmStackFrames(e));
  }
}

(function TestInlinedMultiValueReturnCall() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_ii_v = builder.addType(makeSig([], [kWasmI32, kWasmI32]));
  let sig_ii_i = builder.addType(makeSig([kWasmI32], [kWasmI32, kWasmI32]));

  // Make trapper large enough not to be inlined into main.
  let trapper = builder.addFunction('trapper', sig_ii_v)
      .addBody([...new Array(60).fill(kExprNop), kExprUnreachable]);
  let caller = builder.addFunction('caller', sig_ii_i)
      .addBody([
        kExprLocalGet, 0,
        kExprIf, kWasmVoid,
          kExprReturnCall, trapper.index,
        kExprEnd,
        kExprI32Const, 1,
        kExprI32Const, 2,
      ]);
  builder.addFunction('main', sig_ii_i)
      .addBody([kExprLocalGet, 0, kExprCallFunction, caller.index])
      .exportFunc();

  let instance = builder.instantiate();
  assertTrapsWithStack(
      'unreachable', ['trapper', 'main'],
      () => instance.exports.main(1));

  for (let i = 0; i < 20; i++) {
    instance.exports.main(0);
  }
  %WasmTierUpFunction(instance.exports.main);

  assertTrapsWithStack(
      'unreachable', ['trapper', 'main'],
      () => instance.exports.main(1));
})();

(function TestInlinedTailCallMultiValueReturnCall() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_ii_v = builder.addType(makeSig([], [kWasmI32, kWasmI32]));
  let sig_ii_i = builder.addType(makeSig([kWasmI32], [kWasmI32, kWasmI32]));

  let trapper = builder.addFunction('trapper', sig_ii_v)
      .addBody([...new Array(60).fill(kExprNop), kExprUnreachable]);
  let caller = builder.addFunction('caller', sig_ii_i)
      .addBody([
        kExprLocalGet, 0,
        kExprIf, kWasmVoid,
          kExprReturnCall, trapper.index,
        kExprEnd,
        kExprI32Const, 1,
        kExprI32Const, 2,
      ]);
  let middle = builder.addFunction('middle', sig_ii_i)
      .addBody([kExprLocalGet, 0, kExprReturnCall, caller.index]);
  builder.addFunction('main', sig_ii_i)
      .addBody([kExprLocalGet, 0, kExprCallFunction, middle.index])
      .exportFunc();

  let instance = builder.instantiate();
  assertTrapsWithStack(
      'unreachable', ['trapper', 'main'],
      () => instance.exports.main(1));

  for (let i = 0; i < 20; i++) {
    instance.exports.main(0);
  }
  %WasmTierUpFunction(instance.exports.main);

  assertTrapsWithStack(
      'unreachable', ['trapper', 'main'],
      () => instance.exports.main(1));
})();

(function TestInlinedMultiValueReturnCallIndirect() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_ii_v = builder.addType(makeSig([], [kWasmI32, kWasmI32]));
  let sig_ii_i = builder.addType(makeSig([kWasmI32], [kWasmI32, kWasmI32]));

  let callee = builder.addFunction('callee', sig_ii_v)
      .addBody([kExprI32Const, 1, kExprI32Const, 2]);
  let trapper = builder.addFunction('trapper', sig_ii_v)
      .addBody([...new Array(60).fill(kExprNop), kExprUnreachable]);
  let table = builder.addTable(kWasmFuncRef, 2).index;
  builder.addActiveElementSegment(
      table, wasmI32Const(0), [callee.index, trapper.index]);

  let caller = builder.addFunction('caller', sig_ii_i)
      .addBody([kExprLocalGet, 0, kExprReturnCallIndirect, sig_ii_v, table]);
  builder.addFunction('main', sig_ii_i)
      .addBody([kExprLocalGet, 0, kExprCallFunction, caller.index])
      .exportFunc();

  let instance = builder.instantiate();
  assertTrapsWithStack(
      'unreachable', ['trapper', 'main'],
      () => instance.exports.main(1));

  for (let i = 0; i < 20; i++) {
    instance.exports.main(0);
  }
  %WasmTierUpFunction(instance.exports.main);

  assertTrapsWithStack(
      'unreachable', ['trapper', 'main'],
      () => instance.exports.main(1));
})();

(function TestInlinedMultiValueReturnCallRefSlowPath() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_ii_v = builder.addType(makeSig([], [kWasmI32, kWasmI32]));
  let fn_sig = builder.addType(
      makeSig([wasmRefNullType(sig_ii_v)], [kWasmI32, kWasmI32]));
  let imp = builder.addImport('m', 'imp', sig_ii_v);
  builder.addExport('imp', imp);

  builder.addFunction('callee', sig_ii_v)
      .addBody([kExprI32Const, 1, kExprI32Const, 2])
      .exportFunc();
  builder.addFunction('trapper', sig_ii_v)
      .addBody([kExprUnreachable])
      .exportFunc();
  let caller = builder.addFunction('caller', fn_sig)
      .addBody([kExprLocalGet, 0, kExprReturnCallRef, sig_ii_v]);
  let middle = builder.addFunction('middle', fn_sig)
      .addBody([kExprLocalGet, 0, kExprReturnCall, caller.index]);
  builder.addFunction('main', fn_sig)
      .addBody([kExprLocalGet, 0, kExprCallFunction, middle.index])
      .exportFunc();

  let instance = builder.instantiate({m: {imp: () => [1, 2]}});
  for (let i = 0; i < 20; i++) {
    instance.exports.main(instance.exports.callee);
  }
  instance.exports.main(instance.exports.imp);
  %WasmTierUpFunction(instance.exports.main);

  assertTrapsWithStack(
      'unreachable', ['trapper', 'main'],
      () => instance.exports.main(instance.exports.trapper));
})();

(function TestInlinedMultiValueReturnCallWithCatch() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_ii_v = builder.addType(makeSig([], [kWasmI32, kWasmI32]));
  let sig_ii_i = builder.addType(makeSig([kWasmI32], [kWasmI32, kWasmI32]));
  let js_tag = builder.addImportedTag('m', 'tag', kSig_v_r);
  let js_throw = builder.addImport('m', 'throwErr', sig_ii_v);

  // Make trapper large enough not to be inlined into main.
  let trapper = builder.addFunction('trapper', sig_ii_v)
      .addBody([...new Array(150).fill(kExprNop), kExprCallFunction, js_throw]);
  let caller = builder.addFunction('caller', sig_ii_i)
      .addBody([
        kExprLocalGet, 0,
        kExprIf, kWasmVoid,
          kExprReturnCall, trapper.index,
        kExprEnd,
        kExprI32Const, 1,
        kExprI32Const, 2,
      ]);
  builder.addFunction('main', makeSig([kWasmI32], [kWasmExternRef]))
      .addBody([
        kExprBlock, kExternRefCode,
          kExprTryTable, kWasmVoid, 1,
            kCatchNoRef, js_tag, 0,
            kExprLocalGet, 0,
            kExprCallFunction, caller.index,
            kExprDrop, kExprDrop,
          kExprEnd,
          kExprRefNull, kExternRefCode,
        kExprEnd,
      ])
      .exportFunc();

  let instance = builder.instantiate({
    m: {
      tag: WebAssembly.JSTag,
      throwErr: () => { throw new Error('boom'); },
    },
  });
  let err1 = instance.exports.main(1);
  assertInstanceof(err1, Error);
  assertEquals(['trapper', 'main'], getWasmStackFrames(err1));

  for (let i = 0; i < 20; i++) {
    assertEquals(null, instance.exports.main(0));
  }
  %WasmTierUpFunction(instance.exports.main);

  let err2 = instance.exports.main(1);
  assertInstanceof(err2, Error);
  assertEquals(['trapper', 'main'], getWasmStackFrames(err2));
})();

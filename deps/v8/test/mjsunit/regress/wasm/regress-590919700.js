// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --no-wasm-native-module-cache

// Verify that Turboshaft restores the caller's source-position origin after
// speculatively inlining a call target, so traps and calls on the non-inlined
// slow path report the caller's location and trap reason rather than the
// inlined callee's closing `end`.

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

(function TestReturnCallRefNullSlowPath() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig = builder.addType(kSig_v_v);
  let caller_sig = builder.addType(makeSig([wasmRefNullType(sig)], []));

  builder.addFunction('caller', caller_sig)
      .addBody([kExprLocalGet, 0, kExprReturnCallRef, sig])
      .exportFunc();
  builder.addFunction('callee', sig).addBody([]).exportFunc();

  let instance = builder.instantiate();
  for (let i = 0; i < 20; i++) {
    instance.exports.caller(instance.exports.callee);
  }
  %WasmTierUpFunction(instance.exports.caller);

  assertTrapsWithStack(
      'dereferencing a null pointer', ['caller'],
      () => instance.exports.caller(null));
})();

(function TestCallRefSlowPath() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig = builder.addType(kSig_v_v);
  let caller_sig = builder.addType(makeSig([wasmRefNullType(sig)], []));
  let imp = builder.addImport('m', 'imp', sig);
  builder.addExport('imp', imp);

  builder.addFunction('caller', caller_sig)
      .addBody([kExprLocalGet, 0, kExprCallRef, sig])
      .exportFunc();
  builder.addFunction('callee', sig).addBody([]).exportFunc();
  builder.addFunction('trapper', sig).addBody([kExprUnreachable]).exportFunc();

  let instance = builder.instantiate({m: {imp: () => {}}});
  // Include a non-inlinable imported target in feedback so Turboshaft emits a
  // non-inlined slow path instead of a deopt check.
  for (let i = 0; i < 20; i++) {
    instance.exports.caller(instance.exports.callee);
  }
  instance.exports.caller(instance.exports.imp);
  %WasmTierUpFunction(instance.exports.caller);

  assertTrapsWithStack(
      'dereferencing a null pointer', ['caller'],
      () => instance.exports.caller(null));
  assertTrapsWithStack(
      'unreachable', ['trapper', 'caller'],
      () => instance.exports.caller(instance.exports.trapper));
})();

(function TestReturnCallIndirectNullSlowPath() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig = builder.addType(kSig_v_v);
  let table = builder.addTable(kWasmFuncRef, 2, 2);

  builder.addFunction('caller', kSig_v_i)
      .addBody([kExprLocalGet, 0, kExprReturnCallIndirect, sig, table.index])
      .exportFunc();
  let callee = builder.addFunction('callee', sig).addBody([]);
  builder.addActiveElementSegment(
      table.index, wasmI32Const(0), [[kExprRefFunc, callee.index]],
      kWasmFuncRef);

  let instance = builder.instantiate();
  for (let i = 0; i < 20; i++) {
    instance.exports.caller(0);
  }
  %WasmTierUpFunction(instance.exports.caller);

  assertTrapsWithStack(
      'null function', ['caller'], () => instance.exports.caller(1));
})();

(function TestCallIndirectSlowPath() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig = builder.addType(kSig_v_v);
  let table = builder.addTable(kWasmFuncRef, 4, 4);
  let imp = builder.addImport('m', 'imp', sig);

  builder.addFunction('caller', kSig_v_i)
      .addBody([kExprLocalGet, 0, kExprCallIndirect, sig, table.index])
      .exportFunc();
  let callee = builder.addFunction('callee', sig).addBody([]);
  let trapper = builder.addFunction('trapper', sig).addBody([kExprUnreachable]);
  builder.addActiveElementSegment(
      table.index, wasmI32Const(0),
      [
        [kExprRefFunc, callee.index],
        [kExprRefFunc, imp],
        [kExprRefFunc, trapper.index],
      ],
      kWasmFuncRef);

  let instance = builder.instantiate({m: {imp: () => {}}});
  // Include a non-inlinable imported target in feedback so Turboshaft emits a
  // non-inlined slow path instead of a deopt check.
  for (let i = 0; i < 20; i++) {
    instance.exports.caller(0);
  }
  instance.exports.caller(1);
  %WasmTierUpFunction(instance.exports.caller);

  assertTrapsWithStack(
      'null function', ['caller'], () => instance.exports.caller(3));
  assertTrapsWithStack(
      'unreachable', ['trapper', 'caller'], () => instance.exports.caller(2));
})();

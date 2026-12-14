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

(function TestInlinedTailCallDirectReturnCall() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  // Make trapper large enough not to be inlined into main.
  let trapper = builder.addFunction('trapper', kSig_v_v)
      .addBody([...new Array(60).fill(kExprNop), kExprUnreachable]);
  let caller = builder.addFunction('caller', kSig_v_i)
      .addBody([
        kExprLocalGet, 0,
        kExprIf, kWasmVoid,
          kExprReturnCall, trapper.index,
        kExprEnd,
      ]);
  let middle = builder.addFunction('middle', kSig_v_i)
      .addBody([kExprLocalGet, 0, kExprReturnCall, caller.index]);
  builder.addFunction('main', kSig_v_i)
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

(function TestInlinedTailCallReturnCallRefSlowPath() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig = builder.addType(kSig_v_v);
  let fn_sig = builder.addType(makeSig([wasmRefNullType(sig)], []));
  let imp = builder.addImport('m', 'imp', sig);
  builder.addExport('imp', imp);

  builder.addFunction('callee', sig).addBody([]).exportFunc();
  builder.addFunction('trapper', sig)
      .addBody([kExprUnreachable])
      .exportFunc();
  let caller = builder.addFunction('caller', fn_sig)
      .addBody([kExprLocalGet, 0, kExprReturnCallRef, sig]);
  let middle = builder.addFunction('middle', fn_sig)
      .addBody([kExprLocalGet, 0, kExprReturnCall, caller.index]);
  builder.addFunction('main', fn_sig)
      .addBody([kExprLocalGet, 0, kExprCallFunction, middle.index])
      .exportFunc();

  let instance = builder.instantiate({m: {imp: () => {}}});
  for (let i = 0; i < 20; i++) {
    instance.exports.main(instance.exports.callee);
  }
  instance.exports.main(instance.exports.imp);
  %WasmTierUpFunction(instance.exports.main);

  assertTrapsWithStack(
      'unreachable', ['trapper', 'main'],
      () => instance.exports.main(instance.exports.trapper));
})();

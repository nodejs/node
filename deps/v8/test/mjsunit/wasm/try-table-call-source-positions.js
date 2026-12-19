// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --no-wasm-native-module-cache

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

function getWasmStackFrames(error) {
  let regex = /at ([^ ]+) \(wasm:.*:wasm-function\[\d+\]:(0x[0-9a-f]+)\)/g;
  return [...error.stack.matchAll(regex)].map(m => [m[1], m[2]]);
}

function captureTrapFrames(fn) {
  try {
    fn();
    assertUnreachable('expected trap');
  } catch (e) {
    assertInstanceof(e, WebAssembly.RuntimeError);
    assertEquals('unreachable', e.message);
    return getWasmStackFrames(e);
  }
}

(function TestCallInTryTableSourcePosition() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let tag = builder.addTag(kSig_v_v);

  // Large enough not to be inlined into main.
  let trapper = builder.addFunction('trapper', kSig_v_v)
      .addBody([...new Array(200).fill(kExprNop), kExprUnreachable]);
  builder.addFunction('main', kSig_v_i)
      .addBody([
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1,
            kCatchNoRef, tag, 0,
            kExprLocalGet, 0,
            kExprIf, kWasmVoid,
              kExprCallFunction, trapper.index,
            kExprElse,
              kExprNop, kExprNop,
              kExprCallFunction, trapper.index,
            kExprEnd,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();

  let instance = builder.instantiate();
  let liftoff_then = captureTrapFrames(() => instance.exports.main(1));
  let liftoff_else = captureTrapFrames(() => instance.exports.main(0));
  assertNotEquals(liftoff_then[1][1], liftoff_else[1][1]);

  %WasmTierUpFunction(instance.exports.main);
  let turboshaft_then = captureTrapFrames(() => instance.exports.main(1));
  let turboshaft_else = captureTrapFrames(() => instance.exports.main(0));

  assertEquals(liftoff_then, turboshaft_then);
  assertEquals(liftoff_else, turboshaft_else);
})();

(function TestInlinedReturnCallInTryTable() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  builder.addMemory(1, 1);
  let tag = builder.addTag(kSig_v_v);

  // Large enough not to be inlined into main.
  let trapper = builder.addFunction('trapper', kSig_v_i)
      .addBody([...new Array(200).fill(kExprNop), kExprUnreachable]);
  let middle = builder.addFunction('middle', kSig_v_i)
      .addBody([
        kExprLocalGet, 0,
        kExprIf, kWasmVoid,
          // Trapping load records a source position in `middle`; the following
          // CheckException call must emit its own parent position rather than
          // falling back to this load's position.
          kExprLocalGet, 0, kExprI32LoadMem, 0, 0,
          kExprReturnCall, trapper.index,
        kExprEnd,
      ]);
  builder.addFunction('main', kSig_v_i)
      .addBody([
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1,
            kCatchNoRef, tag, 0,
            kExprLocalGet, 0, kExprCallFunction, middle.index,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();

  let instance = builder.instantiate();
  let liftoff_frames = captureTrapFrames(() => instance.exports.main(1));
  assertEquals(['trapper', 'main'], liftoff_frames.map(f => f[0]));

  for (let i = 0; i < 20; i++) {
    instance.exports.main(0);
  }
  %WasmTierUpFunction(instance.exports.main);
  let turboshaft_frames = captureTrapFrames(() => instance.exports.main(1));

  assertEquals(liftoff_frames, turboshaft_frames);
})();

(function TestInlinedReturnCallRefSlowPathInTryTable() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let tag = builder.addTag(kSig_v_v);
  let sig = builder.addType(kSig_v_v);
  let fn_sig = builder.addType(makeSig([wasmRefNullType(sig)], []));
  let imp = builder.addImport('m', 'imp', sig);
  builder.addExport('imp', imp);

  builder.addFunction('callee', sig).addBody([]).exportFunc();
  // Large enough not to be inlined into main.
  builder.addFunction('trapper', sig)
      .addBody([...new Array(200).fill(kExprNop), kExprUnreachable])
      .exportFunc();
  let caller = builder.addFunction('caller', fn_sig)
      .addBody([kExprLocalGet, 0, kExprReturnCallRef, sig]);
  builder.addFunction('main', fn_sig)
      .addBody([
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1,
            kCatchNoRef, tag, 0,
            kExprLocalGet, 0, kExprCallFunction, caller.index,
          kExprEnd,
        kExprEnd,
      ])
      .exportFunc();

  let instance = builder.instantiate({m: {imp: () => {}}});
  for (let i = 0; i < 20; i++) {
    instance.exports.main(instance.exports.callee);
  }
  // Record a non-inlineable target so the return_call_ref keeps a slow-path
  // call instead of emitting a deopt.
  instance.exports.main(instance.exports.imp);

  let liftoff_frames =
      captureTrapFrames(() => instance.exports.main(instance.exports.trapper));
  assertEquals(['trapper', 'main'], liftoff_frames.map(f => f[0]));

  %WasmTierUpFunction(instance.exports.main);
  let turboshaft_frames =
      captureTrapFrames(() => instance.exports.main(instance.exports.trapper));

  assertEquals(liftoff_frames, turboshaft_frames);
})();

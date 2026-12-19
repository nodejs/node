// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-revectorize --allow-natives-syntax --turbo-verify-allocation

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Regression test for https://crbug.com/587772968.
//
// On x64 with --wasm-revectorize, Simd256Extract128Lane(lane=0) is elided via
// EmitIdentity so the kSimd128 value shares a virtual register with its
// kSimd256 producer. When that value is spilled to a 4-slot stack slot (e.g.,
// [fp_stack:7|s256] covering slots 4..7) and its low 128 bits are passed to a
// tail call at the same anchor index ([fp_stack:7|s128], covering slots 6..7)
// while other tail-call arguments overwrite the dead upper slots (4..5), the
// narrowing self-move `[fp_stack:7|s128] = [fp_stack:7|s256]` must not be
// treated as redundant before GapResolver.
(function TestTailCallNarrowingSimd256SpillSlot() {
  const kNumTailI64After = 6;
  const calleeParams = [
    kWasmI64, kWasmI64, kWasmI64, kWasmI64, kWasmI64,  // 5 GP register params
    kWasmF64, kWasmF64, kWasmF64, kWasmF64, kWasmF64, kWasmF64,  // 6 FP params
    kWasmS128,  // stack slot 7 (slots 6..7)
    ...new Array(kNumTailI64After).fill(kWasmI64),  // stack slots 5..0
  ];

  const builder = new WasmModuleBuilder();
  builder.addMemory(1, 1);
  builder.exportMemoryAs('memory');

  // Keep both helpers above the inlining budget.
  const noop = builder.addFunction('noop', kSig_v_v).addBody(
      new Array(2000).fill(kExprNop));

  const callee =
      builder.addFunction('callee', makeSig(calleeParams, [kWasmI64]))
          .addBody([
            ...new Array(2000).fill(kExprNop),
            // Store the full v128 argument so both lane 0 (slot 7) and lane 1
            // (slot 6, adjacent to overwritten dead slot 5) are verified.
            ...wasmI32Const(96),
            kExprLocalGet, 11,
            kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(0),
            kExprLocalGet, 11,
            kSimdPrefix, kExprI64x2ExtractLane, 0,
          ]);

  const callerBody = [
    // local 1 = v128.load(addr + 0) + v128.load(addr + 32)
    kExprLocalGet, 0, kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(0),
    kExprLocalGet, 0, kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(32),
    kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Add),
    kExprLocalSet, 1,
    // local 2 = v128.load(addr + 16) + v128.load(addr + 48)
    kExprLocalGet, 0, kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(16),
    kExprLocalGet, 0, kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(48),
    kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Add),
    kExprLocalSet, 2,
    // Adjacent stores trigger revectorization of (local 1, local 2) into a
    // single kSimd256 virtual register.
    kExprLocalGet, 0, kExprLocalGet, 1,
    kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(64),
    kExprLocalGet, 0, kExprLocalGet, 2,
    kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(80),
    // Spill the kSimd256 virtual register across the call to [fp_stack:7|s256].
    kExprCallFunction, noop.index,
    ...wasmI64Const(1), ...wasmI64Const(2), ...wasmI64Const(3),
    ...wasmI64Const(4), ...wasmI64Const(5),
    ...wasmF64Const(1.0), ...wasmF64Const(2.0), ...wasmF64Const(3.0),
    ...wasmF64Const(4.0), ...wasmF64Const(5.0), ...wasmF64Const(6.0),
    // Pass lane 0 (local 1) at [fp_stack:7|s128] while the 6 trailing i64
    // arguments overwrite slots 5..0 (including the upper half slots 4..5).
    kExprLocalGet, 1,
    ...new Array(kNumTailI64After).fill(wasmI64Const(0x41414141n)).flat(),
    kExprReturnCall, callee.index,
  ];

  builder.addFunction('caller', makeSig([kWasmI32], [kWasmI64]))
      .addLocals(kWasmS128, 2)
      .addBody(callerBody)
      .exportFunc();

  const instance = builder.instantiate();
  const mem = new DataView(instance.exports.memory.buffer);
  for (let i = 0; i < 16; ++i) {
    mem.setUint32(i * 4, i + 1, true);
  }
  const readU32s = (byteOffset, count) => Array.from(
      {length: count}, (_, i) => mem.getUint32(byteOffset + i * 4, true));

  // local 1 lanes: [1+9, 2+10, 3+11, 4+12] = [10, 12, 14, 16]
  // local 2 lanes: [5+13, 6+14, 7+15, 8+16] = [18, 20, 22, 24]
  const expectedLowI64 = 10n | (12n << 32n);
  const expectedStores = [10, 12, 14, 16, 18, 20, 22, 24];
  const expectedArg = [10, 12, 14, 16];

  // Run once on Liftoff first, then tier up to TurboFan (revectorizer).
  assertEquals(expectedLowI64, instance.exports.caller(0));
  assertEquals(expectedStores, readU32s(64, 8));
  assertEquals(expectedArg, readU32s(96, 4));

  %WasmTierUpFunction(instance.exports.caller);
  new Uint8Array(instance.exports.memory.buffer, 64, 48).fill(0);
  assertEquals(expectedLowI64, instance.exports.caller(0));
  assertEquals(expectedStores, readU32s(64, 8));
  assertEquals(expectedArg, readU32s(96, 4));
})();

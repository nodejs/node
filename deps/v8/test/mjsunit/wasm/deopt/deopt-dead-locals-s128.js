// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-deopt --allow-natives-syntax
// Flags: --wasm-inlining --liftoff --no-jit-fuzzing

d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

// Exercises deoptimization with both register- and stack-allocated dead s128
// locals alongside live s128 locals.
(function TestDeoptDeadS128Locals() {
  let builder = new WasmModuleBuilder();
  let funcRefT = builder.addType(kSig_i_i);

  builder.addFunction("inc", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Add])
    .exportFunc();
  builder.addFunction("dec", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Sub])
    .exportFunc();

  // Create 30 dead s128 locals (exceeding FP register count on ia32, arm, x64,
  // and arm64 so some live in registers and some on stack in Liftoff) plus 1
  // live s128 local.
  const kDeadS128Count = 30;
  let body = [];
  for (let i = 0; i < kDeadS128Count; ++i) {
    body.push(kExprI32Const, i + 1, kSimdPrefix, kExprI32x4Splat,
              kExprLocalSet, 2 + i);
  }
  const liveS128 = 2 + kDeadS128Count;
  body.push(
      kExprI32Const, 7, kSimdPrefix, kExprI32x4Splat, kExprLocalSet, liveS128,
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprCallRef, funcRefT,
      // Check both low (lane 0) and high (lane 2) halves for 32-bit ARM
      // fp_reg_pair coverage.
      kExprLocalGet, liveS128, kSimdPrefix, kExprI32x4ExtractLane, 0,
      kExprI32Add,
      kExprLocalGet, liveS128, kSimdPrefix, kExprI32x4ExtractLane, 2,
      kExprI32Add,
  );

  let mainSig = makeSig([kWasmI32, wasmRefType(funcRefT)], [kWasmI32]);
  builder.addFunction("main", mainSig)
    .addLocals(kWasmS128, kDeadS128Count + 1)
    .addBody(body).exportFunc();

  let wasm = builder.instantiate().exports;
  assertEquals(11 + 7 + 7, wasm.main(10, wasm.inc));
  %WasmTierUpFunction(wasm.main);
  assertEquals(11 + 7 + 7, wasm.main(10, wasm.inc));
  if (%IsWasmTieringPredictable()) {
    assertTrue(%IsTurboFanFunction(wasm.main));
  }
  assertEquals(9 + 7 + 7, wasm.main(10, wasm.dec));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
})();

(function TestAliasedLiveAndDeadS128Register() {
  // Verify dead s128 local aliasing a lower-indexed live s128 local's register
  // does not clobber the live s128 value (including high_fp on 32-bit ARM)
  // during deoptimization.
  let builder = new WasmModuleBuilder();
  let funcRefT = builder.addType(kSig_i_i);

  builder.addFunction("inc", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Add])
    .exportFunc();
  builder.addFunction("dec", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Sub])
    .exportFunc();

  let mainSig = makeSig([kWasmI32, wasmRefType(funcRefT)], [kWasmI32]);
  builder.addFunction("main", mainSig)
    .addLocals(kWasmS128, 2)  // 2: live, 3: dead (aliases 2)
    .addBody([
      kExprLocalGet, 0, kSimdPrefix, kExprI32x4Splat, kExprLocalSet, 2,
      kExprLocalGet, 2, kExprLocalSet, 3,  // dead s128 aliases live s128 reg!
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprCallRef, funcRefT,
      kExprLocalGet, 2, kSimdPrefix, kExprI32x4ExtractLane, 0,
      kExprI32Add,
      kExprLocalGet, 2, kSimdPrefix, kExprI32x4ExtractLane, 2,
      kExprI32Add,
    ]).exportFunc();

  let wasm = builder.instantiate().exports;
  assertEquals(11 + 10 + 10, wasm.main(10, wasm.inc));
  %WasmTierUpFunction(wasm.main);
  assertEquals(11 + 10 + 10, wasm.main(10, wasm.inc));
  if (%IsWasmTieringPredictable()) {
    assertTrue(%IsTurboFanFunction(wasm.main));
  }
  assertEquals(9 + 10 + 10, wasm.main(10, wasm.dec));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
})();

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// A trapping v128.load64_zero must not be folded into f64x2.promote_low_f32x4
// across an intervening trapping operation.
(function TestTrappingSimdLoadTransformNotFoldedAcrossTrap() {
  const builder = new WasmModuleBuilder();
  builder.addMemory(1, 1);

  builder.addFunction('f', makeSig([kWasmI32, kWasmI32], [kWasmF64]))
      .addBody([
        kExprLocalGet, 0,
        kSimdPrefix, kExprS128Load64Zero, 0, 0,
        kExprI32Const, 1,
        kExprLocalGet, 1,
        kExprI32DivS,
        kExprDrop,
        kSimdPrefix, kExprF64x2PromoteLowF32x4,
        kSimdPrefix, kExprF64x2ExtractLane, 0,
      ])
      .exportFunc();

  const instance = builder.instantiate();
  assertTraps(kTrapMemOutOfBounds, () => instance.exports.f(65536, 0));
})();

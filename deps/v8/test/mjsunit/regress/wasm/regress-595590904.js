// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// A trapping struct.get (performing an implicit null check via the trap
// handler) must not be folded into a later float binop across a subsequent
// non-trapping struct.get whose null check was eliminated by the first one.
// Reaching the second struct.get with null faults inside WasmNull's unmapped
// payload at a non-trapping PC without raising kTrapNullDereference.
(function TestTrappingStructGetNotFoldedAcrossDependentLoad() {
  const builder = new WasmModuleBuilder();
  const struct = builder.addStruct([
    makeField(kWasmF64, false),
    makeField(kWasmI32, false),
  ]);

  builder.addFunction('f', makeSig([wasmRefNullType(struct)], [kWasmF64]))
      .addLocals(kWasmF64, 1)
      .addBody([
        kExprLocalGet, 0,
        kGCPrefix, kExprStructGet, struct, 0,
        kExprLocalSet, 1,
        kExprLocalGet, 0,
        kGCPrefix, kExprStructGet, struct, 1,
        kExprF64SConvertI32,
        kExprLocalGet, 1,
        kExprF64Add,
      ])
      .exportFunc();

  const instance = builder.instantiate();
  assertTraps(kTrapNullDereference, () => instance.exports.f(null));
})();

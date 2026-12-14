// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wide-arithmetic --no-liftoff --no-wasm-opt
// Flags: --no-wasm-lazy-compilation

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
const sig_block = builder.addType(makeSig([], [
  kWasmI64, kWasmArrayRef, kWasmI64, kWasmI64, kWasmEqRef, kWasmArrayRef,
  kWasmExnRef,
]));
const sig_tag = builder.addType(makeSig(
    [kWasmI64, kWasmArrayRef, kWasmI64, kWasmI64, kWasmEqRef, kWasmArrayRef],
    []));
const tag = builder.addTag(sig_tag);

builder.addFunction('main', kSig_v_v)
    .addLocals(kWasmI64, 2)       // 0..1
    .addLocals(kWasmArrayRef, 2)  // 2..3
    .addLocals(kWasmI64, 2)       // 4..5
    .addLocals(kWasmArrayRef, 1)  // 6
    .addLocals(kWasmI64, 2)       // 7..8
    .addBody([
      kExprBlock, sig_block,
        ...wasmI64Const(-4096),
        kExprLocalSet, 0,
        kExprRefNull, kArrayRefCode,
        kExprLocalSet, 2,
        kExprLocalGet, 1,
        kExprLocalGet, 2,
        kExprLocalGet, 1,
        kExprLocalGet, 0,
        kExprLocalGet, 2,
        kExprLocalGet, 2,
        kExprRefNull, kExnRefCode,
        kExprBrOnNonNull, 0,
        kExprLocalSet, 3,
        kExprDrop,
        kExprLocalSet, 4,
        kExprLocalSet, 5,
        kExprLocalSet, 6,
        kExprLocalSet, 7,
        kExprLocalGet, 4,
        kExprLocalGet, 0,
        kNumericPrefix, kExprI64MulWideS,
        kExprLocalSet, 8,
        kExprDrop,
        kExprLocalGet, 7,
        kExprLocalGet, 6,
        kExprLocalGet, 5,
        kExprLocalGet, 8,
        kExprLocalGet, 2,
        kExprLocalGet, 3,
        kExprThrow, tag,
      kExprEnd,
      kExprDrop,
      kExprDrop,
      kExprDrop,
      kExprDrop,
      kExprDrop,
      kExprDrop,
      kExprDrop,
    ])
    .exportFunc();

builder.instantiate();

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wasmfx

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
const sig_v_i = builder.addType(kSig_v_i);
const sig_v_v = builder.addType(kSig_v_v);
const cont_v_i = builder.addCont(sig_v_i);
const cont_v_v = builder.addCont(sig_v_v);
const tag_i = builder.addTag(makeSig([kWasmI32], []));
const block_sig = builder.addType(
    makeSig([], [kWasmI32, wasmRefType(cont_v_v)]));
const struct_type = builder.addStruct([makeField(kWasmI32, true)]);

const maybe_suspend = builder.addFunction('maybe_suspend', sig_v_i).addBody([
  kExprLocalGet, 0,
  kExprIf, kWasmVoid,
    kExprI32Const, 42,
    kExprSuspend, tag_i,
  kExprEnd,
]).exportFunc();

const make_cont =
    builder.addFunction('make_cont', makeSig([], [wasmRefType(cont_v_i)]))
        .addBody([
          kExprRefFunc, maybe_suspend.index,
          kExprContNew, cont_v_i,
        ]);

const num_locals = 8;
const body = [
  // Trigger WasmGC loop peeling on the loop below.
  kGCPrefix, kExprStructNewDefault, struct_type,
  kExprDrop,
  kExprBlock, block_sig,
    kExprLoop, kWasmVoid,
];
for (let i = 1; i <= num_locals; i++) {
  body.push(
      kExprLocalGet, i,
      kExprI32Const, 5 + i,
      kExprI32Add,
      kExprLocalSet, i);
}
body.push(
      // Suspend when local 0 reaches 0 (iteration 0 = peeled, >0 = loop body).
      kExprLocalGet, 0,
      kExprI32Eqz,
      kExprCallFunction, make_cont.index,
      kExprResume, cont_v_i, 1, kOnSuspend, tag_i, 1,

      kExprLocalGet, 0,
      kExprI32Const, 1,
      kExprI32Sub,
      kExprLocalSet, 0,
      kExprBr, 0,
    kExprEnd,
    kExprUnreachable,
  kExprEnd,
  // Resume the suspended continuation to completion to validate the
  // CatchBlockBegin Phi as well.
  kExprResume, cont_v_v, 0,
);
for (let i = 1; i <= num_locals; i++) {
  body.push(kExprLocalGet, i, kExprI32Add);
}

builder.addFunction('main', kSig_i_i)
    .addLocals(kWasmI32, num_locals)
    .addBody(body)
    .exportFunc();

const instance = builder.instantiate();
// Sum of (5 + 1) .. (5 + 8) = 6 + 7 + 8 + 9 + 10 + 11 + 12 + 13 = 76.
// Peeled iteration (suspend on iteration 0): 42 + 1 * 76 = 118.
assertEquals(118, instance.exports.main(0));
// Unpeeled loop body (suspend on iteration 2): 42 + 3 * 76 = 270.
assertEquals(270, instance.exports.main(2));

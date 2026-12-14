// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-random-rescheduling --no-liftoff

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
const $struct = builder.addStruct([makeField(kWasmF64, false)]);
const $pow = builder.addImport('m', 'pow', kSig_d_dd);

// Math.pow(x, 0.5) is a pure operation that is later lowered to a branch. If
// the rescheduler places one between the allocation and the store that
// initializes its immutable field, the store ends up in a different block than
// the allocation. The store has to follow the whole chain, and the chain is
// long enough that the allocation is practically never scheduled after it.
const pow_chain = [];
for (let i = 0; i < 32; i++) {
  pow_chain.push(...wasmF64Const(0.5), kExprCallFunction, $pow);
}

builder.addFunction('main', kSig_d_d)
  .addBody([
    kExprLocalGet, 0,
    ...pow_chain,
    kGCPrefix, kExprStructNew, $struct,
    kGCPrefix, kExprStructGet, $struct, 0,
  ])
  .exportFunc();

const instance = builder.instantiate({m: {pow: Math.pow}});
assertEquals(1, instance.exports.main(1));

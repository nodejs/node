// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --liftoff --no-wasm-tier-up
// Flags: --wasm-enforce-bounds-checks

// Liftoff code uses an i32 returned by optimized code, whose register may
// have a non-zero high word, as a memory index.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
const wrap = builder.addFunction('wrap', kSig_i_l)
    .addBody([kExprLocalGet, 0, kExprI32ConvertI64])
    .exportFunc();
builder.addFunction('load', kSig_i_l)
    .addBody([
      kExprLocalGet, 0, kExprCallFunction, wrap.index,
      kExprI32LoadMem, 0, 0
    ])
    .exportFunc();
builder.addFunction('store', makeSig([kWasmI64, kWasmI32], []))
    .addBody([
      kExprLocalGet, 0, kExprCallFunction, wrap.index,
      kExprLocalGet, 1,
      kExprI32StoreMem, 0, 0
    ])
    .exportFunc();
builder.addFunction('notify', kSig_i_l)
    .addBody([
      kExprLocalGet, 0, kExprCallFunction, wrap.index,
      kExprI32Const, 1,
      kAtomicPrefix, kExprAtomicNotify, 2, 0
    ])
    .exportFunc();

const {exports} = builder.instantiate();

function test() {
  for (const high of [0n, 1n, 0xdeadbeefn]) {
    const base = high << 32n;
    exports.store(base | 16n, 42);
    assertEquals(42, exports.load(16n));
    assertEquals(42, exports.load(base | 16n));
    exports.store(base | 0xfffcn, 7);
    assertEquals(7, exports.load(base | 0xfffcn));
    assertTraps(kTrapMemOutOfBounds, () => exports.store(base | 0xfffdn, 1));
    assertTraps(kTrapMemOutOfBounds, () => exports.load(base | 0x10000n));
    assertEquals(0, exports.notify(base | 16n));
  }
}

test();
%WasmTierUpFunction(exports.wrap);
test();

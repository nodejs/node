// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-revectorize --no-liftoff

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
builder.exportMemoryAs('memory');

builder.addFunction('f', makeSig([kWasmAnyRef, kWasmI32], []))
  .addLocals(kWasmS128, 2)
  .addBody([
    // v0 = i32x4.replace_lane 0 (v128.const 0) (local.get 1)
    ...wasmS128Const(new Array(16).fill(0)),
    kExprLocalGet, 1,
    kSimdPrefix, kExprI32x4ReplaceLane, 0,
    kExprLocalSet, 2,

    // v1 = i32x4.replace_lane 0 (v128.const 0)
    //        (ref.is_null (extern.convert_any (local.get 0)))
    ...wasmS128Const(new Array(16).fill(0)),
    kExprLocalGet, 0,
    kGCPrefix, kExprExternConvertAny,
    kExprRefIsNull,
    kSimdPrefix, kExprI32x4ReplaceLane, 0,
    kExprLocalSet, 3,

    // mem[0] = i32x4.add(i32x4.add(v0, v0), v0)
    kExprI32Const, 0,
    kExprLocalGet, 2,
    kExprLocalGet, 2,
    kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Add),
    kExprLocalGet, 2,
    kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Add),
    kSimdPrefix, kExprS128StoreMem, 0, 0,

    // mem[16] = i32x4.add(i32x4.add(v1, v1), v1)
    kExprI32Const, 0,
    kExprLocalGet, 3,
    kExprLocalGet, 3,
    kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Add),
    kExprLocalGet, 3,
    kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Add),
    kSimdPrefix, kExprS128StoreMem, 0, 16,
  ])
  .exportFunc();

const instance = builder.instantiate();
const view = new Int32Array(instance.exports.memory.buffer);

instance.exports.f(null, 5);
assertEquals(15, view[0]);
assertEquals(3, view[4]);

instance.exports.f({}, 7);
assertEquals(21, view[0]);
assertEquals(0, view[4]);

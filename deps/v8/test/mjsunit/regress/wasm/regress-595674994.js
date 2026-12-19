// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Catch label depth 0xffffffff in try_table must not wrap uint32_t to 0 when
// adjusted for the pushed try_table control entry.
const builder = new WasmModuleBuilder();
builder.addFunction('main', kSig_v_v)
    .addBody([
      kExprTryTable, kWasmVoid, 1,
        kCatchAllNoRef, ...wasmUnsignedLeb(0xffffffff),
      kExprEnd,
    ])
    .exportFunc();

assertThrows(() => builder.instantiate(), WebAssembly.CompileError);

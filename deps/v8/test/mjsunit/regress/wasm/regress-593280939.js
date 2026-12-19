// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --wasm-imported-strings-utf8 --gc-global

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Module 2 holds a funcref table and tail-calls into table[0] after clearing
// the slot, dropping the last reference to module 1's instance.
const builder2 = new WasmModuleBuilder();
const sig2 = builder2.addType(makeSig([kWasmExternRef], [kWasmAnyRef]));
const table = builder2.addTable(wasmRefNullType(sig2), 1, 1).exportAs('table');
builder2.addFunction('run', sig2)
    .addLocals(wasmRefNullType(sig2), 1)
    .addBody([
      kExprI32Const, 0,
      kExprTableGet, table.index,
      kExprLocalSet, 1,
      kExprI32Const, 0,
      kExprRefNull, sig2,
      kExprTableSet, table.index,
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprReturnCallRef, sig2,
    ])
    .exportFunc();

const inst2 = builder2.instantiate();
// Tier up `run` before populating the table so Liftoff call_ref feedback does
// not retain `wrapper` (and therefore module 1's instance).
%WasmTierUpFunction(inst2.exports.run);

// Module 1 imports `wasm:text-encoder` `encodeStringToUTF8Array` and tail-calls
// it from `wrapper`, which runs in Liftoff as a tail call to the JS builtin.
const builder1 = new WasmModuleBuilder();
builder1.startRecGroup();
const array_i8 = builder1.addArray(kWasmI8, {final: true});
builder1.endRecGroup();
const sig_encode = makeSig([kWasmExternRef], [wasmRefType(array_i8)]);
const encode_imp = builder1.addImport(
    'wasm:text-encoder', 'encodeStringToUTF8Array', sig_encode);
builder1.addFunction('wrapper', makeSig([kWasmExternRef], [kWasmAnyRef]))
    .addBody([
      kExprLocalGet, 0,
      kExprReturnCall, encode_imp,
    ])
    .exportFunc();

const bytes1 = builder1.toBuffer();

function populateTableWithM1(tbl) {
  const mod1 = new WebAssembly.Module(bytes1, {builtins: ['text-encoder']});
  const inst1 = new WebAssembly.Instance(mod1, {});
  tbl.set(0, inst1.exports.wrapper);
}
populateTableWithM1(inst2.exports.table);

const consStr = 'A'.repeat(20) + 'B'.repeat(1000);
%SetAllocationTimeout(1, 1, false);
const result = inst2.exports.run(consStr);
%SetAllocationTimeout(-1, 0, true);

// Verify the returned array has the canonical (array (mut i8)) RTT and valid
// UTF-8 contents by casting and reading it from a fresh module instance.
const builder3 = new WasmModuleBuilder();
builder3.startRecGroup();
const array_i8_3 = builder3.addArray(kWasmI8, {final: true});
builder3.endRecGroup();
builder3.addFunction('len', makeSig([kWasmAnyRef], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprRefCast, array_i8_3,
      kGCPrefix, kExprArrayLen,
    ])
    .exportFunc();
builder3.addFunction('get', makeSig([kWasmAnyRef, kWasmI32], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprRefCast, array_i8_3,
      kExprLocalGet, 1,
      kGCPrefix, kExprArrayGetU, array_i8_3,
    ])
    .exportFunc();
const inst3 = builder3.instantiate();
assertEquals(1020, inst3.exports.len(result));
assertEquals(65, inst3.exports.get(result, 0));
assertEquals(66, inst3.exports.get(result, 20));
assertEquals(66, inst3.exports.get(result, 1019));

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Loads and stores at constant addresses that do not fit the immediate offset
// of a single instruction.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const kPages = 260;
const addresses = [
  0x1000, 0x4000, 0x4004, 0x7ff8, 0x8000, 0x10000, 0x102178, 0x102179,
  0x1020f1, 0x15cae0, 0x15cac4, 0x3cb22, 0x11000, 0xfff000, 0xfff008,
  0xffffe8, 0xfffff0, 0xfffff7, 0x1000000, 0x1000008
];
const accesses = [
  {load: kExprI32LoadMem8U, store: kExprI32StoreMem8, size: 1, type: kWasmI32},
  {
    load: kExprI32LoadMem16U,
    store: kExprI32StoreMem16,
    size: 2,
    type: kWasmI32
  },
  {load: kExprI32LoadMem, store: kExprI32StoreMem, size: 4, type: kWasmI32},
  {load: kExprI64LoadMem, store: kExprI64StoreMem, size: 8, type: kWasmI64},
  {load: kExprF32LoadMem, store: kExprF32StoreMem, size: 4, type: kWasmF32},
  {load: kExprF64LoadMem, store: kExprF64StoreMem, size: 8, type: kWasmF64},
];

const builder = new WasmModuleBuilder();
builder.addMemory(kPages, kPages);
builder.exportMemoryAs('memory');
for (const address of addresses) {
  for (const access of accesses) {
    const type = access.type;
    const name = `${address}_${access.load}`;
    builder.addFunction('load_' + name, makeSig([], [type]))
        .addBody([...wasmI32Const(address), access.load, 0, 0])
        .exportFunc();
    builder.addFunction('store_' + name, makeSig([type], []))
        .addBody(
            [...wasmI32Const(address), kExprLocalGet, 0, access.store, 0, 0])
        .exportFunc();
  }
}
// The same offsets as the static offset of an access with a dynamic index.
for (const offset of addresses) {
  for (const access of accesses) {
    const type = access.type;
    const name = `${offset}_${access.load}`;
    builder.addFunction('load_indexed_' + name, makeSig([kWasmI32], [type]))
        .addBody(
            [kExprLocalGet, 0, access.load, 0, ...wasmUnsignedLeb(offset)])
        .exportFunc();
    builder.addFunction('store_indexed_' + name, makeSig([kWasmI32, type], []))
        .addBody([
          kExprLocalGet, 0, kExprLocalGet, 1, access.store, 0,
          ...wasmUnsignedLeb(offset)
        ])
        .exportFunc();
  }
}
// Several accesses that share the upper bits of their address, in one block
// and in a loop.
const kShared = 0x102170;
builder.addFunction('sum', makeSig([], [kWasmI32]))
    .addBody([
      ...wasmI32Const(kShared), kExprI32LoadMem, 0, 0,
      ...wasmI32Const(kShared), kExprI32LoadMem16U, 0, 0,
      kExprI32Add,
      ...wasmI32Const(kShared + 8), kExprI32LoadMem8U, 0, 0,
      kExprI32Add,
    ])
    .exportFunc();
builder.addFunction('accumulate', makeSig([kWasmI32], []))
    .addBody([
      kExprLoop, kWasmVoid,
        ...wasmI32Const(kShared + 16),
        ...wasmI32Const(kShared + 16), kExprI32LoadMem, 0, 0,
        kExprLocalGet, 0,
        kExprI32Add,
        kExprI32StoreMem, 0, 0,
        kExprLocalGet, 0,
        kExprI32Const, 1,
        kExprI32Sub,
        kExprLocalTee, 0,
        kExprBrIf, 0,
      kExprEnd,
    ])
    .exportFunc();
const instance = builder.instantiate();
const view = new DataView(instance.exports.memory.buffer);

function check(access, address, load, store) {
  // Guard bytes around the accessed range.
  view.setUint8(address - 1, 0xa5);
  view.setUint8(address + access.size, 0x5a);
  if (access.type === kWasmI64) {
    view.setBigUint64(address, 0x0123456789abcdefn, true);
    assertEquals(0x0123456789abcdefn, load());
    store(-0x0fedcba987654322n);
    assertEquals(-0x0fedcba987654322n, view.getBigInt64(address, true));
  } else if (access.type === kWasmF32) {
    view.setFloat32(address, 1.5, true);
    assertEquals(1.5, load());
    store(-2.25);
    assertEquals(-2.25, view.getFloat32(address, true));
  } else if (access.type === kWasmF64) {
    view.setFloat64(address, 1.1, true);
    assertEquals(1.1, load());
    store(-2.2);
    assertEquals(-2.2, view.getFloat64(address, true));
  } else {
    const suffix = ['', 'Uint8', 'Uint16', '', 'Uint32'][access.size];
    const mask = access.size == 4 ? 0xffffffff : (1 << (8 * access.size)) - 1;
    view['set' + suffix](address, 0x89abcdef & mask, true);
    assertEquals((0x89abcdef & mask) >>> 0, load() >>> 0);
    store(0x12345678);
    assertEquals(0x12345678 & mask, view['get' + suffix](address, true));
  }
  assertEquals(0xa5, view.getUint8(address - 1));
  assertEquals(0x5a, view.getUint8(address + access.size));
}

for (const address of addresses) {
  for (const access of accesses) {
    const name = `${address}_${access.load}`;
    check(
        access, address, instance.exports['load_' + name],
        instance.exports['store_' + name]);
    const load = instance.exports['load_indexed_' + name];
    const store = instance.exports['store_indexed_' + name];
    for (const index of [0, 3, 0x1000, 0x12344]) {
      check(
          access, address + index, () => load(index),
          (value) => store(index, value));
    }
  }
}

view.setUint32(kShared, 0x00030201, true);
view.setUint8(kShared + 8, 0x40);
assertEquals(0x00030201 + 0x0201 + 0x40, instance.exports.sum());
view.setUint32(kShared + 16, 1000, true);
instance.exports.accumulate(10);
assertEquals(1055, view.getUint32(kShared + 16, true));

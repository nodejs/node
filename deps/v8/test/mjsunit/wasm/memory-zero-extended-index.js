// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Loads and stores whose index is the low half of a 64-bit value, or a
// selected one of two such halves.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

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
builder.addMemory(2, 2);
builder.exportMemoryAs('memory');
for (const access of accesses) {
  const type = access.type;
  builder
      .addFunction('load_wrapped_' + access.load, makeSig([kWasmI64], [type]))
      .addBody([kExprLocalGet, 0, kExprI32ConvertI64, access.load, 0, 0])
      .exportFunc();
  builder
      .addFunction(
          'store_wrapped_' + access.load, makeSig([kWasmI64, type], []))
      .addBody([
        kExprLocalGet, 0, kExprI32ConvertI64, kExprLocalGet, 1, access.store, 0,
        0
      ])
      .exportFunc();
  // The index is the low half of the first or of the second parameter.
  const select = [
    kExprLocalGet, 0, kExprI32ConvertI64, kExprLocalGet, 1, kExprI32ConvertI64,
    kExprLocalGet, 2, kExprSelect
  ];
  builder
      .addFunction(
          'load_selected_' + access.load,
          makeSig([kWasmI64, kWasmI64, kWasmI32], [type]))
      .addBody([...select, access.load, 0, 0])
      .exportFunc();
  builder
      .addFunction(
          'store_selected_' + access.load,
          makeSig([kWasmI64, kWasmI64, kWasmI32, type], []))
      .addBody([...select, kExprLocalGet, 3, access.store, 0, 0])
      .exportFunc();
}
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

function test() {
  for (const access of accesses) {
    for (const address of [8, 0x1003, 0x1fff0]) {
      // The upper half of the 64-bit value is not part of the index.
      for (const upper of [0n, 1n, 0xdeadbeefn]) {
        const wide = (upper << 32n) | BigInt(address);
        check(
            access, address,
            () => instance.exports['load_wrapped_' + access.load](wide),
            (value) =>
                instance.exports['store_wrapped_' + access.load](wide, value));
        for (const condition of [0, 1]) {
          const other = (upper << 32n) | 0x800n;
          const a = condition ? wide : other;
          const b = condition ? other : wide;
          check(
              access, address,
              () => instance.exports['load_selected_' + access.load](
                  a, b, condition),
              (value) => instance.exports['store_selected_' + access.load](
                  a, b, condition, value));
        }
      }
    }
  }

  // An index past the end of the memory still traps.
  for (const access of accesses) {
    assertTraps(
        kTrapMemOutOfBounds,
        () => instance.exports['load_wrapped_' + access.load](0xfffffffcn));
    assertTraps(
        kTrapMemOutOfBounds,
        () => instance.exports['load_selected_' + access.load](
            0x1fffffffcn, 0x1fffffff8n, 1));
  }
}

test();
for (const name in instance.exports) {
  if (name === 'memory') continue;
  %WasmTierUpFunction(instance.exports[name]);
}
test();

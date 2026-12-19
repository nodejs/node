// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

(function TestLiftoffArmAtomicCmpxchgAliasedExpected() {
  const memory = new WebAssembly.Memory({initial: 2, maximum: 2, shared: true});
  const u8 = new Uint8Array(memory.buffer);
  const dv = new DataView(memory.buffer);

  const builder = new WasmModuleBuilder();
  builder.addImportedMemory('m', 'memory', 2, 2, true);

  // i32.atomic.rmw8.cmpxchg_u with index == expected (dead local).
  // Index 256 (0x100) has low byte 0, so truncating expected in place via
  // uxtb on ARM32 would clobber offset_reg from 256 to 0.
  builder.addFunction('cmpxchg8_alias', kSig_i_ii)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kExprI32Const, 0,
        kExprLocalSet, 0,
        kAtomicPrefix, kExprI32AtomicCompareExchange8U, 0, 0,
      ])
      .exportFunc();

  // Same with live local 0 (SpillRegister still clobbered offset_reg in place).
  builder.addFunction('cmpxchg8_alias_live', kSig_i_ii)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kAtomicPrefix, kExprI32AtomicCompareExchange8U, 0, 0,
        kExprLocalGet, 0,
        kExprI32Add,
      ])
      .exportFunc();

  // i32.atomic.rmw16.cmpxchg_u with index == expected == 65536 (0x10000).
  builder.addFunction('cmpxchg16_alias', kSig_i_ii)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kExprI32Const, 0,
        kExprLocalSet, 0,
        kAtomicPrefix, kExprI32AtomicCompareExchange16U, 1, 0,
      ])
      .exportFunc();

  // i32.atomic.rmw16.cmpxchg_u with live local 0.
  builder.addFunction('cmpxchg16_alias_live', kSig_i_ii)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kAtomicPrefix, kExprI32AtomicCompareExchange16U, 1, 0,
        kExprLocalGet, 0,
        kExprI32Add,
      ])
      .exportFunc();

  // i64.atomic.rmw8.cmpxchg_u and i64.atomic.rmw16.cmpxchg_u where expected is
  // live in a local (exercises GP register pair handling on 32-bit ARM).
  const kSig_l_ill = makeSig([kWasmI32, kWasmI64, kWasmI64], [kWasmI64]);
  builder.addFunction('cmpxchg64_8_live', kSig_l_ill)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kExprLocalGet, 2,
        kAtomicPrefix, kExprI64AtomicCompareExchange8U, 0, 0,
        kExprLocalGet, 1,
        kExprI64Add,
      ])
      .exportFunc();

  builder.addFunction('cmpxchg64_16_live', kSig_l_ill)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kExprLocalGet, 2,
        kAtomicPrefix, kExprI64AtomicCompareExchange16U, 1, 0,
        kExprLocalGet, 1,
        kExprI64Add,
      ])
      .exportFunc();

  const instance = builder.instantiate({m: {memory}});

  // Case 1: 8-bit CAS at byte offset 256 (expected low byte 0 -> 0x42).
  u8[0] = 0x77;
  u8[256] = 0x00;
  assertEquals(0x00, instance.exports.cmpxchg8_alias(256, 0x42));
  assertEquals(0x77, u8[0]);
  assertEquals(0x42, u8[256]);

  // Case 2: 8-bit CAS with live local 0.
  u8[0] = 0x77;
  u8[256] = 0x00;
  assertEquals(256, instance.exports.cmpxchg8_alias_live(256, 0x55));
  assertEquals(0x77, u8[0]);
  assertEquals(0x55, u8[256]);

  // Case 3: 16-bit CAS at byte offset 65536.
  dv.setUint16(0, 0x1234, true);
  dv.setUint16(65536, 0x0000, true);
  assertEquals(0x0000, instance.exports.cmpxchg16_alias(65536, 0x4321));
  assertEquals(0x1234, dv.getUint16(0, true));
  assertEquals(0x4321, dv.getUint16(65536, true));

  // Case 4: 16-bit CAS with live local 0.
  dv.setUint16(0, 0x1234, true);
  dv.setUint16(65536, 0x0000, true);
  assertEquals(65536, instance.exports.cmpxchg16_alias_live(65536, 0x5678));
  assertEquals(0x1234, dv.getUint16(0, true));
  assertEquals(0x5678, dv.getUint16(65536, true));

  // Case 5: i64 8-bit and 16-bit CAS with live expected value (upper bits in
  // the low 32-bit word set so uxtb/uxth must preserve the live local).
  u8[256] = 0x12;
  assertEquals(
      0x100000112n + 0x12n,
      instance.exports.cmpxchg64_8_live(256, 0x100000112n, 0x34n));
  assertEquals(0x34, u8[256]);

  dv.setUint16(65536, 0x1234, true);
  assertEquals(
      0x100011234n + 0x1234n,
      instance.exports.cmpxchg64_16_live(65536, 0x100011234n, 0x5678n));
  assertEquals(0x5678, dv.getUint16(65536, true));
})();

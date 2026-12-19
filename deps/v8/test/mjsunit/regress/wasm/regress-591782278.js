// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --trace-wasm-memory

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

(function TestLiftoffAtomicTracePreservesIndex() {
  const memory = new WebAssembly.Memory({initial: 1, maximum: 1, shared: true});
  const dv = new DataView(memory.buffer);

  const builder = new WasmModuleBuilder();
  builder.addImportedMemory('m', 'memory', 1, 1, true);

  // Aliased index and value (dead local) for 32-bit, 16-bit, and 8-bit atomic
  // stores. On x64/ia32, xchg clobbered the aliased index register with the
  // previous memory value before TraceMemoryOperation dereferenced it.
  // Near-end static offsets (0xfff0) ensure even 8-bit/16-bit clobbers push
  // TraceMemoryOperation past the 64 KiB page.
  builder.addFunction('store32_alias', kSig_v_i)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprI32Const, 0,
        kExprLocalSet, 0,
        kAtomicPrefix, kExprI32AtomicStore, 2, 0,
      ])
      .exportFunc();

  builder.addFunction('store16_alias', kSig_v_i)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprI32Const, 0,
        kExprLocalSet, 0,
        kAtomicPrefix, kExprI32AtomicStore16U, 1, ...wasmUnsignedLeb(0xfff0),
      ])
      .exportFunc();

  builder.addFunction('store8_alias', kSig_v_i)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprI32Const, 0,
        kExprLocalSet, 0,
        kAtomicPrefix, kExprI32AtomicStore8U, 0, ...wasmUnsignedLeb(0xfff0),
      ])
      .exportFunc();

  // Same with live locals occupying all 3 ia32 byte registers (eax, ecx, edx),
  // exercising the SpillRegister + PopToRegister reload path on ia32.
  builder.addFunction('store8_alias_live', kSig_i_iii)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kAtomicPrefix, kExprI32AtomicStore8U, 0, ...wasmUnsignedLeb(0xfff0),
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kExprI32Add,
        kExprLocalGet, 2,
        kExprI32Add,
      ])
      .exportFunc();

  // i64.atomic.store where index lands in r8 on ARM32 (dead local 6 after
  // occupying r0..r7 with params and locals 3..5), exercising spilling r8
  // across AtomicOp64.
  const kSig_i_iil = makeSig([kWasmI32, kWasmI32, kWasmI64], [kWasmI32]);
  builder.addFunction('store64_arm_r8', kSig_i_iil)
      .addLocals(kWasmI32, 6)
      .addBody([
        kExprLocalGet, 0, kExprI32Const, 1, kExprI32Add, kExprLocalSet, 3,
        kExprLocalGet, 0, kExprI32Const, 2, kExprI32Add, kExprLocalSet, 4,
        kExprLocalGet, 0, kExprI32Const, 3, kExprI32Add, kExprLocalSet, 5,
        kExprLocalGet, 0, kExprI32Const, 4, kExprI32Add, kExprLocalSet, 6,
        kExprLocalGet, 0, kExprI32Const, 5, kExprI32Add, kExprLocalSet, 7,
        kExprLocalGet, 0, kExprI32Const, 6, kExprI32Add, kExprLocalSet, 8,
        kExprLocalGet, 6,
        kExprLocalGet, 2,
        kExprI32Const, 0, kExprLocalSet, 6,
        kAtomicPrefix, kExprI64AtomicStore, 3, 0,
        kExprLocalGet, 3,
        kExprLocalGet, 4, kExprI32Add,
        kExprLocalGet, 5, kExprI32Add,
        kExprLocalGet, 7, kExprI32Add,
        kExprLocalGet, 8, kExprI32Add,
      ])
      .exportFunc();

  // Companion i64.atomic.load where index lands in r8 on ARM32 (dead local 7),
  // exercising spilling r8 across ARM32 AtomicLoad's ldrexd(r8, r9, ...).
  const kSig_l_ii = makeSig([kWasmI32, kWasmI32], [kWasmI64]);
  builder.addFunction('load64_arm_r8', kSig_l_ii)
      .addLocals(kWasmI32, 7)
      .addBody([
        kExprLocalGet, 0, kExprI32Const, 1, kExprI32Add, kExprLocalSet, 2,
        kExprLocalGet, 0, kExprI32Const, 2, kExprI32Add, kExprLocalSet, 3,
        kExprLocalGet, 0, kExprI32Const, 3, kExprI32Add, kExprLocalSet, 4,
        kExprLocalGet, 0, kExprI32Const, 4, kExprI32Add, kExprLocalSet, 5,
        kExprLocalGet, 0, kExprI32Const, 5, kExprI32Add, kExprLocalSet, 6,
        kExprLocalGet, 0, kExprI32Const, 6, kExprI32Add, kExprLocalSet, 7,
        kExprLocalGet, 0, kExprI32Const, 7, kExprI32Add, kExprLocalSet, 8,
        kExprLocalGet, 7,
        kExprI32Const, 0, kExprLocalSet, 7,
        kAtomicPrefix, kExprI64AtomicLoad, 3, 0,
      ])
      .exportFunc();

  // Constant-offset atomic store and load (index == no_reg).
  builder.addFunction('const_offset_store_load', kSig_i_i)
      .addBody([
        kExprI32Const, 0,
        kExprLocalGet, 0,
        kAtomicPrefix, kExprI32AtomicStore, 2, 0,
        kExprI32Const, 0,
        kAtomicPrefix, kExprI32AtomicLoad, 2, 0,
      ])
      .exportFunc();

  const instance = builder.instantiate({m: {memory}});

  // Put values in memory such that clobbering `index` pushes
  // TraceMemoryOperation out of bounds of the 1-page memory.
  dv.setUint32(4, 0x12345678, true);
  instance.exports.store32_alias(4);
  assertEquals(4, dv.getUint32(4, true));

  dv.setUint16(0xfff4, 0xffff, true);
  instance.exports.store16_alias(4);
  assertEquals(4, dv.getUint16(0xfff4, true));

  dv.setUint8(0xfff8, 0xff);
  instance.exports.store8_alias(8);
  assertEquals(8, dv.getUint8(0xfff8));

  dv.setUint8(0xfff9, 0xee);
  assertEquals(9 + 10 + 20, instance.exports.store8_alias_live(9, 10, 20));
  assertEquals(9, dv.getUint8(0xfff9));

  // local 0 = 4 -> local 6 = 8 (8-byte aligned), sum of locals 3,4,5,7,8 = 37.
  dv.setBigUint64(8, 0x1234567812345678n, true);
  assertEquals(37, instance.exports.store64_arm_r8(4, 0, 0x1122334455667788n));
  assertEquals(0x1122334455667788n, dv.getBigUint64(8, true));

  // local 0 = 2 -> local 7 = 8 (8-byte aligned), loads 0x1122334455667788n.
  assertEquals(0x1122334455667788n, instance.exports.load64_arm_r8(2, 0));

  assertEquals(42, instance.exports.const_offset_store_load(42));
})();

(function TestLiftoffAtomicStoreMemory64Trace() {
  const memory = new WebAssembly.Memory(
      {initial: 1n, maximum: 1n, shared: true, address: 'i64'});
  const dv = new DataView(memory.buffer);

  const builder = new WasmModuleBuilder();
  builder.addImportedMemory('m', 'memory', 1, 1, true, true);

  // Aliased 64-bit index and value (dead i64 local), exercising xchgq on x64
  // and PushRegister(kIntPtrKind, ...) / PopToRegister() for memory64.
  builder.addFunction('store64_mem64_alias', kSig_v_l)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprI64Const, 0,
        kExprLocalSet, 0,
        kAtomicPrefix, kExprI64AtomicStore, 3, 0,
      ])
      .exportFunc();

  const instance = builder.instantiate({m: {memory}});

  dv.setBigUint64(8, 0x123456789abcdef0n, true);
  instance.exports.store64_mem64_alias(8n);
  assertEquals(8n, dv.getBigUint64(8, true));
})();

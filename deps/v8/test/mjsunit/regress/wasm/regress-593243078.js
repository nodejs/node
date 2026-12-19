// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wide-arithmetic --turbo-instruction-scheduling

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Regression test for x64 InstructionScheduler ignoring the high-half memory
// addressing mode encoded in MiscField on kX64Add128 / kX64Sub128 when b_low
// is a register/immediate and b_high is a folded 64-bit load.

function addOobFunction(builder, name, opcode) {
  // b_low is a register (AddressingModeField == kMode_None) and b_high is a
  // folded trapping load (MiscField != kMode_None). A long pure multiply chain
  // on out_high gives kX64Add128/kX64Sub128 a longer critical path than the
  // retained trapping load, hoisting the unguarded adcq/sbbq above the trap.
  builder
      .addFunction(
          name,
          makeSig(
              [kWasmI32, kWasmI64, kWasmI64, kWasmI64],
              [kWasmI64, kWasmI64]))
      .addBody([
        kExprLocalGet, 1,       // a_low
        kExprLocalGet, 2,       // a_high
        kExprLocalGet, 3,       // b_low (register)
        kExprLocalGet, 0,       // idx
        kExprI64LoadMem, 3, 0,  // b_high (trapping load, folded into MiscField)
        kNumericPrefix, opcode,
        kExprLocalGet, 1,
        kExprI64Mul,
        kExprLocalGet, 1,
        kExprI64Mul,
        kExprLocalGet, 1,
        kExprI64Mul,
        kExprLocalGet, 1,
        kExprI64Mul,
      ])
      .exportFunc();
}

function addLoadStoreFunction(builder, name, opcode) {
  // Delay a_low with a multiply chain while a subsequent store to mem[0] is
  // ready immediately. Without a load/side-effect flag on kX64Add128 /
  // kX64Sub128, the scheduler moves the store ahead of the memory read.
  builder
      .addFunction(
          name,
          makeSig(
              [kWasmI64, kWasmI64, kWasmI64, kWasmI64],
              [kWasmI64, kWasmI64]))
      .addBody([
        // a_low = a_low * mult^4
        kExprLocalGet, 0,
        kExprLocalGet, 3,
        kExprI64Mul,
        kExprLocalGet, 3,
        kExprI64Mul,
        kExprLocalGet, 3,
        kExprI64Mul,
        kExprLocalGet, 3,
        kExprI64Mul,
        // a_high
        kExprLocalGet, 1,
        // b_low (register)
        kExprLocalGet, 2,
        // b_high = i64.load(0) (folded into MiscField)
        kExprI32Const, 0,
        kExprI64LoadMem, 3, 0,
        kNumericPrefix, opcode,
        // Overwrite mem[0] after the wide add/sub.
        kExprI32Const, 0,
        ...wasmI64Const(999),
        kExprI64StoreMem, 3, 0,
      ])
      .exportFunc();
}

function addStoreLoadFunction(builder, name, opcode) {
  // Delay the stored value with a multiply chain while kX64Add128 / kX64Sub128
  // (with an immediate b_low and folded b_high load from mem[0]) is ready
  // immediately and has a longer critical path. Without a load/side-effect
  // flag, the scheduler hoists the read above the preceding store.
  builder
      .addFunction(
          name,
          makeSig(
              [kWasmI32, kWasmI64, kWasmI64, kWasmI64],
              [kWasmI64, kWasmI64]))
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 3,
        kExprLocalGet, 3,
        kExprI64Mul,
        kExprLocalGet, 3,
        kExprI64Mul,
        kExprLocalGet, 3,
        kExprI64Mul,
        kExprLocalGet, 3,
        kExprI64Mul,
        kExprI64StoreMem, 3, 0,
        kExprLocalGet, 1,       // a_low
        kExprLocalGet, 2,       // a_high
        ...wasmI64Const(2),     // b_low (immediate)
        kExprI32Const, 0,
        kExprI64LoadMem, 3, 0,  // b_high (folded into MiscField)
        kNumericPrefix, opcode,
        kExprLocalGet, 1,
        kExprI64Mul,
        kExprLocalGet, 1,
        kExprI64Mul,
        kExprLocalGet, 1,
        kExprI64Mul,
        kExprLocalGet, 1,
        kExprI64Mul,
        kExprLocalGet, 1,
        kExprI64Mul,
      ])
      .exportFunc();
}

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
builder.exportMemoryAs('memory');

addOobFunction(builder, 'oobAdd', kExprI64Add128);
addOobFunction(builder, 'oobSub', kExprI64Sub128);
addLoadStoreFunction(builder, 'loadStoreAdd', kExprI64Add128);
addLoadStoreFunction(builder, 'loadStoreSub', kExprI64Sub128);
addStoreLoadFunction(builder, 'storeLoadAdd', kExprI64Add128);
addStoreLoadFunction(builder, 'storeLoadSub', kExprI64Sub128);

const instance = builder.instantiate();
const mem = new DataView(instance.exports.memory.buffer);

(function TestAdd128HoistAboveTrap() {
  assertTraps(
      kTrapMemOutOfBounds,
      () => instance.exports.oobAdd(65536 + 0xab8, 3n, 10n, 2n));
})();

(function TestSub128HoistAboveTrap() {
  assertTraps(
      kTrapMemOutOfBounds,
      () => instance.exports.oobSub(65536 + 0xab8, 3n, 10n, 2n));
})();

(function TestAdd128LoadStoreReorder() {
  mem.setBigInt64(0, 100n, true);
  const [lo, hi] = instance.exports.loadStoreAdd(1n, 200n, 2n, 3n);
  assertEquals(83n, lo);
  assertEquals(300n, hi);
})();

(function TestSub128LoadStoreReorder() {
  mem.setBigInt64(0, 100n, true);
  const [lo, hi] = instance.exports.loadStoreSub(1n, 200n, 2n, 3n);
  assertEquals(79n, lo);
  assertEquals(100n, hi);
})();

(function TestAdd128StoreLoadReorder() {
  mem.setBigInt64(0, 999n, true);
  // Stored value is 3^5 = 243; out_high is multiplied by 2^5 = 32.
  const [lo, hi] = instance.exports.storeLoadAdd(0, 2n, 200n, 3n);
  assertEquals(4n, lo);
  assertEquals((200n + 243n) * 32n, hi);
})();

(function TestSub128StoreLoadReorder() {
  mem.setBigInt64(0, 999n, true);
  // Stored value is 3^5 = 243; out_high is multiplied by 2^5 = 32.
  const [lo, hi] = instance.exports.storeLoadSub(0, 2n, 200n, 3n);
  assertEquals(0n, lo);
  assertEquals((200n - 243n) * 32n, hi);
})();

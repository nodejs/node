// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-revectorize --allow-natives-syntax --expose-gc

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
builder.exportMemoryAs('memory');

const boxType = builder.addStruct([makeField(kWasmAnyRef, true)]);
const arrayType = builder.addArray(kWasmAnyRef);

builder.addFunction('makeBox', makeSig([], [wasmRefType(boxType)]))
    .addBody([kGCPrefix, kExprStructNewDefault, boxType])
    .exportFunc();

builder.addFunction('makeArray', makeSig([kWasmI32], [wasmRefType(arrayType)]))
    .addBody([kExprLocalGet, 0, kGCPrefix, kExprArrayNewDefault, arrayType])
    .exportFunc();

// Simd256 value, f64 parameter, and v128 local all live across a
// write-barriered struct.set (and a struct.get for TSAN load coverage).
builder
    .addFunction(
        'structSetLiveYmm',
        makeSig(
            [wasmRefType(boxType), kWasmAnyRef, kWasmI32, kWasmF64],
            [kWasmF64, kWasmAnyRef]))
    .addLocals(kWasmS128, 3)
    .addLocals(kWasmAnyRef, 1)
    .addBody([
      // Load a separate v128 value (not revectorized) to ensure XMM registers
      // are preserved alongside YMM registers when SaveFPRegsMode is kIgnore.
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(128),
      kExprLocalSet, 6,

      // Two adjacent i32x4.add ops revectorize into one Simd256 YMM register.
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(0),
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(32),
      kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Add),
      kExprLocalSet, 4,

      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(16),
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(48),
      kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Add),
      kExprLocalSet, 5,

      // First store materializes the Simd256 value before the write barrier.
      kExprLocalGet, 2,
      kExprLocalGet, 4,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(64),
      kExprLocalGet, 2,
      kExprLocalGet, 5,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(80),

      // Live field load (for TSAN load coverage) and write-barriered
      // old->young store while the Simd256 value is live in a YMM register.
      kExprLocalGet, 0,
      kGCPrefix, kExprStructGet, boxType, 0,
      kExprLocalSet, 7,
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kGCPrefix, kExprStructSet, boxType, 0,

      // Second store uses the same live Simd256 value after the barrier.
      kExprLocalGet, 2,
      kExprLocalGet, 4,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(96),
      kExprLocalGet, 2,
      kExprLocalGet, 5,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(112),

      // Store the live v128 local and return the live f64 parameter and field.
      kExprLocalGet, 2,
      kExprLocalGet, 6,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(144),
      kExprLocalGet, 3,
      kExprLocalGet, 7,
    ])
    .exportFunc();

// Multiple Simd256 values live across a write-barriered array.set.
builder
    .addFunction(
        'arraySetLiveYmm',
        makeSig([wasmRefType(arrayType), kWasmAnyRef, kWasmI32], []))
    .addLocals(kWasmS128, 4)
    .addBody([
      // First Simd256 value: mem[0..32] + mem[32..64].
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(0),
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(32),
      kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Add),
      kExprLocalSet, 3,

      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(16),
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(48),
      kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Add),
      kExprLocalSet, 4,

      // Second Simd256 value: mem[32..64] - mem[0..32].
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(32),
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(0),
      kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Sub),
      kExprLocalSet, 5,

      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(48),
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128LoadMem, 0, ...wasmUnsignedLeb(16),
      kSimdPrefix, ...wasmUnsignedLeb(kExprI32x4Sub),
      kExprLocalSet, 6,

      // First stores materialize both Simd256 values before array.set.
      kExprLocalGet, 2,
      kExprLocalGet, 3,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(64),
      kExprLocalGet, 2,
      kExprLocalGet, 4,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(80),
      kExprLocalGet, 2,
      kExprLocalGet, 5,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(160),
      kExprLocalGet, 2,
      kExprLocalGet, 6,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(176),

      // Write-barriered old->young array store.
      kExprLocalGet, 0,
      kExprI32Const, 0,
      kExprLocalGet, 1,
      kGCPrefix, kExprArraySet, arrayType,

      // Second stores reuse both live Simd256 values.
      kExprLocalGet, 2,
      kExprLocalGet, 3,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(96),
      kExprLocalGet, 2,
      kExprLocalGet, 4,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(112),
      kExprLocalGet, 2,
      kExprLocalGet, 5,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(192),
      kExprLocalGet, 2,
      kExprLocalGet, 6,
      kSimdPrefix, kExprS128StoreMem, 0, ...wasmUnsignedLeb(208),
    ])
    .exportFunc();

const instance = builder.instantiate();
const mem = new DataView(instance.exports.memory.buffer);
for (let i = 0; i < 16; ++i) {
  mem.setUint32(i * 4, i + 1, true);
}
for (let i = 0; i < 4; ++i) {
  mem.setUint32(128 + i * 4, 100 + i, true);
}

const readU32s = (byteOffset, count) => Array.from(
    {length: count}, (_, i) => mem.getUint32(byteOffset + i * 4, true));
const expectedAdd = [10, 12, 14, 16, 18, 20, 22, 24];
const expectedSub = [8, 8, 8, 8, 8, 8, 8, 8];
const expectedV128 = [100, 101, 102, 103];
const expectedF64 = 42.75;

function runCheck() {
  // Full GC promotes oldBox/oldArr to old space and clears OLD_TO_NEW SlotSets,
  // ensuring the next old->young write enters InsertIntoRememberedSet in C++.
  const oldBox = instance.exports.makeBox();
  const oldArr = instance.exports.makeArray(1);
  gc();

  new Uint8Array(instance.exports.memory.buffer, 64, 64).fill(0);
  new Uint8Array(instance.exports.memory.buffer, 144, 80).fill(0);

  const youngBox = instance.exports.makeBox();
  assertEquals(
      [expectedF64, null],
      instance.exports.structSetLiveYmm(oldBox, youngBox, 0, expectedF64));
  assertEquals(expectedAdd, readU32s(64, 8));
  assertEquals(expectedAdd, readU32s(96, 8));
  assertEquals(expectedV128, readU32s(144, 4));

  // Clear SlotSets again before arraySetLiveYmm so it also takes the C++ path.
  gc();
  new Uint8Array(instance.exports.memory.buffer, 64, 64).fill(0);
  new Uint8Array(instance.exports.memory.buffer, 160, 64).fill(0);

  const youngBox2 = instance.exports.makeBox();
  instance.exports.arraySetLiveYmm(oldArr, youngBox2, 0);
  assertEquals(expectedAdd, readU32s(64, 8));
  assertEquals(expectedAdd, readU32s(96, 8));
  assertEquals(expectedSub, readU32s(160, 8));
  assertEquals(expectedSub, readU32s(192, 8));
}

runCheck();
%WasmTierUpFunction(instance.exports.structSetLiveYmm);
%WasmTierUpFunction(instance.exports.arraySetLiveYmm);
runCheck();

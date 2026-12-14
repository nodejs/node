// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-gc

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

function runGcCycle() {
  gc({type: 'minor'});
  gc({type: 'minor'});
  gc({type: 'major'});
}

// Emit an odd non-pointer bit pattern for scalar fields so any accidental GC
// visit of a scalar slot fails immediately instead of silently skipping a
// zero/Smi-tagged value (kSmiTag == 0).
function emitNonPointerScalar(type) {
  switch (type) {
    case kWasmI32:
      return wasmI32Const(0x55);
    case kWasmI64:
      return wasmI64Const(0x55_0000_0055n);
    case kWasmF32:
      return [...wasmI32Const(0x55), kExprF32ReinterpretI32];
    case kWasmF64:
      return [...wasmI64Const(0x55_0000_0055n), kExprF64ReinterpretI64];
    default:
      throw new Error('Unexpected scalar type: ' + type);
  }
}

// Helper that defines a WasmStruct type from `fieldTypes` (where ref fields
// hold `wasmRefNullType(box)`), plus exported `make_<name>(seed)` and
// `sum_<name>(obj)` functions that initialize all scalar fields with odd
// non-pointer bit patterns and sum all ref fields at `refIndices`.
function addStructCase(builder, box, name, fieldTypes, refIndices) {
  const fields = fieldTypes.map(t => makeField(t, true));
  const structIdx = builder.addStruct(fields);

  const refOrder = new Map(refIndices.map((idx, k) => [idx, k]));
  const makeBody = [];
  let expectedSum = 0;
  for (let i = 0; i < fieldTypes.length; i++) {
    if (refOrder.has(i)) {
      const delta = (refOrder.get(i) + 1) * 7;
      expectedSum += delta;
      makeBody.push(
          kExprLocalGet, 0, ...wasmI32Const(delta), kExprI32Add,
          kGCPrefix, kExprStructNew, ...wasmUnsignedLeb(box));
    } else {
      makeBody.push(...emitNonPointerScalar(fieldTypes[i]));
    }
  }
  makeBody.push(
      kGCPrefix, kExprStructNew, ...wasmUnsignedLeb(structIdx),
      kGCPrefix, kExprExternConvertAny);

  builder.addFunction('make_' + name, makeSig([kWasmI32], [kWasmExternRef]))
      .addBody(makeBody)
      .exportFunc();

  const sumBody = [
    kExprLocalGet, 0,
    kGCPrefix, kExprAnyConvertExtern,
    kGCPrefix, kExprRefCast, ...wasmUnsignedLeb(structIdx),
    kExprLocalSet, 1,
    ...wasmI32Const(0),
  ];
  for (const idx of refIndices) {
    sumBody.push(
        kExprLocalGet, 1,
        kGCPrefix, kExprStructGet, ...wasmUnsignedLeb(structIdx),
        ...wasmUnsignedLeb(idx),
        kGCPrefix, kExprStructGet, ...wasmUnsignedLeb(box), 0,
        kExprI32Add);
  }
  builder.addFunction('sum_' + name, makeSig([kWasmExternRef], [kWasmI32]))
      .addLocals(wasmRefNullType(structIdx), 1)
      .addBody(sumBody)
      .exportFunc();

  return {name, refCount: refIndices.length, expectedDelta: expectedSum};
}

function makeFields(count, scalarType, refIndices, box) {
  const refSet = new Set(refIndices);
  const res = [];
  for (let i = 0; i < count; i++) {
    res.push(refSet.has(i) ? wasmRefNullType(box) : scalarType);
  }
  return res;
}

(function TestWasmStructTaggedBitmaskAndOverflow() {
  const builder = new WasmModuleBuilder();
  const box = builder.addStruct([makeField(kWasmI32, true)]);

  const cases = [
    // Scalar-only struct (mask == 0).
    addStructCase(builder, box, 'no_refs',
                  [kWasmI32, kWasmI64, kWasmF32, kWasmF64], []),
    // Single contiguous run starting at non-zero slot.
    addStructCase(builder, box, 'single_run_mid',
                  makeFields(8, kWasmI32, [2, 3, 4], box), [2, 3, 4]),
    // Single contiguous run ending at bit 30 on pointer-compressed builds
    // (exercises carry into bit 31 without uint32 overflow).
    addStructCase(builder, box, 'single_run_slot30',
                  makeFields(31, kWasmI32, [28, 29, 30], box), [28, 29, 30]),
    // All 31 fast-path slots tagged (mask == 0x7fffffff) on both
    // pointer-compressed and uncompressed builds (exercises bit-30 carry into
    // bit 31 regardless of kTaggedSize).
    addStructCase(builder, box, 'all_refs_31',
                  Array(31).fill(wasmRefNullType(box)),
                  Array.from({length: 31}, (_, i) => i)),
    // Multiple non-contiguous runs spanning bit 0 through bit 30.
    addStructCase(builder, box, 'multi_run',
                  makeFields(31, kWasmI32, [0, 1, 5, 11, 12, 13, 30], box),
                  [0, 1, 5, 11, 12, 13, 30]),
    // Exact first overflow slot (slot 31 on pointer-compressed builds).
    addStructCase(builder, box, 'overflow_slot31',
                  makeFields(32, kWasmI32, [0, 31], box), [0, 31]),
    // Guaranteed overflow on both pointer-compressed (slot 60) and
    // uncompressed (slot 31) builds.
    addStructCase(builder, box, 'overflow_slot31_i64',
                  makeFields(32, kWasmI64, [0, 15, 31], box), [0, 15, 31]),
    // Exact Map::instance_size_in_words_ capacity boundary (255 words stored vs
    // 256 words sentinel fallback): 253 vs 254 i32-sized fields on 4-byte
    // pointer-compressed builds, and 253 vs 254 i64-sized fields on 8-byte
    // uncompressed builds (2-word WasmStruct header).
    addStructCase(builder, box, 'size_255w_pc',
                  makeFields(253, kWasmI32, [0, 252], box), [0, 252]),
    addStructCase(builder, box, 'size_256w_pc',
                  makeFields(254, kWasmI32, [0, 253], box), [0, 253]),
    addStructCase(builder, box, 'size_255w_full',
                  makeFields(253, kWasmI64, [0, 252], box), [0, 252]),
    addStructCase(builder, box, 'size_256w_full',
                  makeFields(254, kWasmI64, [0, 253], box), [0, 253]),
  ];

  const instance = builder.instantiate();

  // Allocate multiple instances per layout in young space, then run minor +
  // promotion + major GC and verify every referenced box survived intact.
  for (const c of cases) {
    const objs = [];
    for (let s = 1; s <= 16; s++) {
      objs.push({seed: s * 100, obj: instance.exports['make_' + c.name](s * 100)});
    }
    runGcCycle();
    for (const {seed, obj} of objs) {
      assertEquals(seed * c.refCount + c.expectedDelta,
                   instance.exports['sum_' + c.name](obj));
    }
  }
})();

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-gc --wasm-custom-descriptors --no-wasm-merged-descriptors

// Exercises the non-merged custom descriptor layout where descriptor structs
// are WASM_STRUCT_TYPE with bit 0 of the tagged-field bitmask reserved for the
// described RTT Map slot.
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

function makeFieldTypes(count, scalarType, refIndices, box) {
  const refSet = new Set(refIndices);
  const res = [];
  for (let i = 0; i < count; i++) {
    res.push(refSet.has(i) ? wasmRefNullType(box) : scalarType);
  }
  return res;
}

(function TestUnmergedCustomDescriptorBodyDescriptor() {
  const builder = new WasmModuleBuilder();
  const box = builder.addStruct([makeField(kWasmI32, true)]);

  builder.startRecGroup();
  const baseIdx = builder.nextTypeIndex();
  const kDescribedEmpty = baseIdx;
  const kDescribedFast = baseIdx + 1;
  const kDescribedOverflow = baseIdx + 2;
  const kDescEmpty = baseIdx + 3;
  const kDescFast = baseIdx + 4;
  const kDescOverflow = baseIdx + 5;

  const describedEmpty = builder.addStruct({
    fields: [makeField(kWasmI32, true)],
    descriptor: kDescEmpty,
  });
  const describedFast = builder.addStruct({
    fields: [makeField(kWasmI32, true)],
    descriptor: kDescFast,
  });
  const describedOverflow = builder.addStruct({
    fields: [makeField(kWasmI32, true)],
    descriptor: kDescOverflow,
  });

  // 0-field descriptor: mask == 0x1 (only described_rtt at slot 0).
  const descEmptyTypes = [];
  const descEmpty = builder.addStruct({
    fields: [],
    describes: describedEmpty,
  });
  // Fast-bitmask descriptor: bit 0 (described_rtt) + payload ref fields.
  const fastRefs = [0, 2, 10];
  const descFastTypes = makeFieldTypes(12, kWasmI32, fastRefs, box);
  const descFast = builder.addStruct({
    fields: descFastTypes.map(t => makeField(t, true)),
    describes: describedFast,
  });
  // Overflow descriptor: ref at slot >= 31, taking IterateBodySlow's
  // descriptor path.
  const overflowRefs = [0, 31];
  const descOverflowTypes = makeFieldTypes(32, kWasmI64, overflowRefs, box);
  const descOverflow = builder.addStruct({
    fields: descOverflowTypes.map(t => makeField(t, true)),
    describes: describedOverflow,
  });
  builder.endRecGroup();

  function emitCase(name, describedIdx, descIdx, descTypes, refIndices) {
    const descGlobal = builder.addGlobal(
        wasmRefNullType(descIdx).exact(), true, false,
        [kExprRefNull, kNullRefCode]);
    const refOrder = new Map(refIndices.map((idx, k) => [idx, k]));
    const makeDescBody = [];
    let expected = 0;
    for (let i = 0; i < descTypes.length; i++) {
      if (refOrder.has(i)) {
        const val = (refOrder.get(i) + 1) * 13;
        expected += val;
        makeDescBody.push(...wasmI32Const(val), kGCPrefix, kExprStructNew, box);
      } else {
        makeDescBody.push(...emitNonPointerScalar(descTypes[i]));
      }
    }
    makeDescBody.push(
        kGCPrefix, kExprStructNew, ...wasmUnsignedLeb(descIdx),
        kExprGlobalSet, ...wasmUnsignedLeb(descGlobal.index));
    builder.addFunction('makeDesc_' + name, makeSig([], []))
        .addBody(makeDescBody)
        .exportFunc();

    // After GC, instantiate a described struct from the surviving descriptor
    // (validates described_rtt at slot 0) and sum the descriptor's ref fields.
    const checkBody = [
      ...emitNonPointerScalar(kWasmI32),
      kExprGlobalGet, ...wasmUnsignedLeb(descGlobal.index),
      kExprRefAsNonNull,
      kGCPrefix, kExprStructNewDesc, ...wasmUnsignedLeb(describedIdx),
      kGCPrefix, kExprRefGetDesc, ...wasmUnsignedLeb(describedIdx),
      kExprLocalSet, 0,
      ...wasmI32Const(0),
    ];
    for (const idx of refIndices) {
      checkBody.push(
          kExprLocalGet, 0,
          kGCPrefix, kExprStructGet, ...wasmUnsignedLeb(descIdx),
          ...wasmUnsignedLeb(idx),
          kGCPrefix, kExprStructGet, box, 0,
          kExprI32Add);
    }
    builder.addFunction('check_' + name, makeSig([], [kWasmI32]))
        .addLocals(wasmRefNullType(descIdx), 1)
        .addBody(checkBody)
        .exportFunc();
    return expected;
  }

  const expEmpty =
      emitCase('empty', describedEmpty, descEmpty, descEmptyTypes, []);
  const expFast =
      emitCase('fast', describedFast, descFast, descFastTypes, fastRefs);
  const expOverflow = emitCase(
      'overflow', describedOverflow, descOverflow, descOverflowTypes,
      overflowRefs);

  const instance = builder.instantiate();
  instance.exports.makeDesc_empty();
  instance.exports.makeDesc_fast();
  instance.exports.makeDesc_overflow();

  runGcCycle();

  assertEquals(expEmpty, instance.exports.check_empty());
  assertEquals(expFast, instance.exports.check_fast());
  assertEquals(expOverflow, instance.exports.check_overflow());
})();

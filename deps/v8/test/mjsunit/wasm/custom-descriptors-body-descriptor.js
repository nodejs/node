// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-gc --wasm-custom-descriptors --wasm-merged-descriptors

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

(function TestWasmCustomMapBodyDescriptor() {
  const builder = new WasmModuleBuilder();
  const box = builder.addStruct([makeField(kWasmI32, true)]);

  builder.startRecGroup();
  const baseIdx = builder.nextTypeIndex();
  const kDescribed0 = baseIdx;
  const kDescribed1 = baseIdx + 1;
  const kDescribed2 = baseIdx + 2;
  const kDescEmpty = baseIdx + 3;
  const kDescFast = baseIdx + 4;
  const kDescOverflow = baseIdx + 5;

  const described0Refs = [];
  const described0Types = [kWasmI32];
  const described0 = builder.addStruct({
    fields: described0Types.map(t => makeField(t, true)),
    descriptor: kDescEmpty,
  });

  const described1Refs = [1];
  const described1Types = [kWasmI32, wasmRefNullType(box)];
  const described1 = builder.addStruct({
    fields: described1Types.map(t => makeField(t, true)),
    descriptor: kDescFast,
  });
  // Exceeds JSObject::kMaxInstanceSize (256+ words on both PC and non-PC
  // builds), exercising WasmCustomMap's kVariableSizeSentinel fallback.
  const described2Refs = [0, 255];
  const described2Types = makeFieldTypes(256, kWasmF64, described2Refs, box);
  const described2 = builder.addStruct({
    fields: described2Types.map(t => makeField(t, true)),
    descriptor: kDescOverflow,
  });

  // Scalar-only WasmCustomMap (mask == 0).
  const descEmptyRefs = [];
  const descEmptyTypes = [kWasmI32, kWasmF64];
  const descEmpty = builder.addStruct({
    fields: descEmptyTypes.map(t => makeField(t, true)),
    describes: described0,
  });
  // Multi-run fast-bitmask WasmCustomMap hitting slot 30 on pointer-compressed
  // builds.
  const fastRefs = [0, 2, 3, 14, 30];
  const descFastTypes = makeFieldTypes(31, kWasmI32, fastRefs, box);
  const descFast = builder.addStruct({
    fields: descFastTypes.map(t => makeField(t, true)),
    describes: described1,
  });
  // Overflow WasmCustomMap (ref at slot >= 31 on both PC and non-PC builds).
  const overflowRefs = [0, 12, 31];
  const descOverflowTypes = makeFieldTypes(32, kWasmI64, overflowRefs, box);
  const descOverflow = builder.addStruct({
    fields: descOverflowTypes.map(t => makeField(t, true)),
    describes: described2,
  });
  builder.endRecGroup();

  function emitMakeAndSum(
      name, describedIdx, describedTypes, describedRefIndices, descIdx,
      descTypes, descRefIndices) {
    const describedRefOrder =
        new Map(describedRefIndices.map((idx, k) => [idx, k]));
    const descRefOrder = new Map(descRefIndices.map((idx, k) => [idx, k]));
    const makeBody = [];
    let expected = 0;

    for (let i = 0; i < describedTypes.length; i++) {
      if (describedRefOrder.has(i)) {
        const val = (describedRefOrder.get(i) + 1) * 101;
        expected += val;
        makeBody.push(...wasmI32Const(val), kGCPrefix, kExprStructNew, box);
      } else {
        makeBody.push(...emitNonPointerScalar(describedTypes[i]));
      }
    }
    for (let i = 0; i < descTypes.length; i++) {
      if (descRefOrder.has(i)) {
        const val = (descRefOrder.get(i) + 1) * 11;
        expected += val;
        makeBody.push(...wasmI32Const(val), kGCPrefix, kExprStructNew, box);
      } else {
        makeBody.push(...emitNonPointerScalar(descTypes[i]));
      }
    }
    makeBody.push(
        kGCPrefix, kExprStructNew, ...wasmUnsignedLeb(descIdx),
        kGCPrefix, kExprStructNewDesc, ...wasmUnsignedLeb(describedIdx),
        kGCPrefix, kExprExternConvertAny);
    builder.addFunction('make_' + name, makeSig([], [kWasmExternRef]))
        .addBody(makeBody)
        .exportFunc();

    const sumBody = [
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      kGCPrefix, kExprRefCast, ...wasmUnsignedLeb(describedIdx),
      kExprLocalTee, 1,
      kGCPrefix, kExprRefGetDesc, ...wasmUnsignedLeb(describedIdx),
      kExprLocalSet, 2,
      ...wasmI32Const(0),
    ];
    for (const idx of describedRefIndices) {
      sumBody.push(
          kExprLocalGet, 1,
          kGCPrefix, kExprStructGet, ...wasmUnsignedLeb(describedIdx),
          ...wasmUnsignedLeb(idx),
          kGCPrefix, kExprStructGet, box, 0,
          kExprI32Add);
    }
    for (const idx of descRefIndices) {
      sumBody.push(
          kExprLocalGet, 2,
          kGCPrefix, kExprStructGet, ...wasmUnsignedLeb(descIdx),
          ...wasmUnsignedLeb(idx),
          kGCPrefix, kExprStructGet, box, 0,
          kExprI32Add);
    }
    builder.addFunction('sum_' + name, makeSig([kWasmExternRef], [kWasmI32]))
        .addLocals(wasmRefNullType(describedIdx), 1)
        .addLocals(wasmRefNullType(descIdx), 1)
        .addBody(sumBody)
        .exportFunc();
    return expected;
  }

  const expEmpty = emitMakeAndSum(
      'empty', described0, described0Types, described0Refs, descEmpty,
      descEmptyTypes, descEmptyRefs);
  const expFast = emitMakeAndSum(
      'fast', described1, described1Types, described1Refs, descFast,
      descFastTypes, fastRefs);
  const expOverflow = emitMakeAndSum(
      'overflow', described2, described2Types, described2Refs, descOverflow,
      descOverflowTypes, overflowRefs);

  const instance = builder.instantiate();
  const oEmpty = instance.exports.make_empty();
  const oFast = instance.exports.make_fast();
  const oOverflow = instance.exports.make_overflow();

  runGcCycle();

  assertEquals(expEmpty, instance.exports.sum_empty(oEmpty));
  assertEquals(expFast, instance.exports.sum_fast(oFast));
  assertEquals(expOverflow, instance.exports.sum_overflow(oOverflow));
})();

(function TestWasmCustomMapChainedDescriptors() {
  // Exercises a WasmCustomMap describing another WasmCustomMap.
  const builder = new WasmModuleBuilder();
  const box = builder.addStruct([makeField(kWasmI32, true)]);

  builder.startRecGroup();
  const baseIdx = builder.nextTypeIndex();
  const leaf = builder.addStruct({
    fields: [makeField(kWasmI32, true), makeField(wasmRefNullType(box), true)],
    descriptor: baseIdx + 1,
  });
  const midDesc = builder.addStruct({
    fields: [makeField(wasmRefNullType(box), true), makeField(kWasmI64, true)],
    describes: leaf,
    descriptor: baseIdx + 2,
  });
  const metaDesc = builder.addStruct({
    fields: [makeField(kWasmI32, true), makeField(wasmRefNullType(box), true)],
    describes: midDesc,
  });
  builder.endRecGroup();

  builder.addFunction('make', makeSig([], [kWasmExternRef]))
      .addBody([
        // leaf fields: (0x55, box(300)), descriptor: midDesc
        ...emitNonPointerScalar(kWasmI32),
        ...wasmI32Const(300), kGCPrefix, kExprStructNew, box,
        // midDesc fields: (box(100), 0x55_0000_0055n), descriptor: metaDesc
        ...wasmI32Const(100), kGCPrefix, kExprStructNew, box,
        ...emitNonPointerScalar(kWasmI64),
        // metaDesc fields: (0x55, box(200))
        ...emitNonPointerScalar(kWasmI32),
        ...wasmI32Const(200), kGCPrefix, kExprStructNew, box,
        kGCPrefix, kExprStructNew, ...wasmUnsignedLeb(metaDesc),
        kGCPrefix, kExprStructNewDesc, ...wasmUnsignedLeb(midDesc),
        kGCPrefix, kExprStructNewDesc, ...wasmUnsignedLeb(leaf),
        kGCPrefix, kExprExternConvertAny,
      ])
      .exportFunc();

  builder.addFunction('sum', makeSig([kWasmExternRef], [kWasmI32]))
      .addLocals(wasmRefNullType(leaf), 1)
      .addLocals(wasmRefNullType(midDesc), 1)
      .addBody([
        kExprLocalGet, 0,
        kGCPrefix, kExprAnyConvertExtern,
        kGCPrefix, kExprRefCast, ...wasmUnsignedLeb(leaf),
        kExprLocalTee, 1,
        kGCPrefix, kExprStructGet, ...wasmUnsignedLeb(leaf), 1,
        kGCPrefix, kExprStructGet, box, 0,
        kExprLocalGet, 1,
        kGCPrefix, kExprRefGetDesc, ...wasmUnsignedLeb(leaf),
        kExprLocalTee, 2,
        kGCPrefix, kExprStructGet, ...wasmUnsignedLeb(midDesc), 0,
        kGCPrefix, kExprStructGet, box, 0,
        kExprI32Add,
        kExprLocalGet, 2,
        kGCPrefix, kExprRefGetDesc, ...wasmUnsignedLeb(midDesc),
        kGCPrefix, kExprStructGet, ...wasmUnsignedLeb(metaDesc), 1,
        kGCPrefix, kExprStructGet, box, 0,
        kExprI32Add,
      ])
      .exportFunc();

  const instance = builder.instantiate();
  const obj = instance.exports.make();
  runGcCycle();
  assertEquals(600, instance.exports.sum(obj));
})();

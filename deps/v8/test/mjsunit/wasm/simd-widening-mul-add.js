// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Additions of an extended multiplication, optionally doubled by a shift.
// Vectors are loaded from memory at multiples of 16 and the result is stored
// at kOutOffset.

const kOutOffset = 256;

const kLaneConfigs = [
  {
    bits: 16,
    add: kExprI16x8Add,
    shl: kExprI16x8Shl,
    lowS: kExprI16x8ExtMulLowI8x16S,
    highS: kExprI16x8ExtMulHighI8x16S,
    lowU: kExprI16x8ExtMulLowI8x16U,
    highU: kExprI16x8ExtMulHighI8x16U,
  },
  {
    bits: 32,
    add: kExprI32x4Add,
    shl: kExprI32x4Shl,
    lowS: kExprI32x4ExtMulLowI16x8S,
    highS: kExprI32x4ExtMulHighI16x8S,
    lowU: kExprI32x4ExtMulLowI16x8U,
    highU: kExprI32x4ExtMulHighI16x8U,
  },
  {
    bits: 64,
    add: kExprI64x2Add,
    shl: kExprI64x2Shl,
    lowS: kExprI64x2ExtMulLowI32x4S,
    highS: kExprI64x2ExtMulHighI32x4S,
    lowU: kExprI64x2ExtMulLowI32x4U,
    highU: kExprI64x2ExtMulHighI32x4U,
  },
];

const kMulKinds = [
  {name: 'lowS', high: false, signed: true},
  {name: 'highS', high: true, signed: true},
  {name: 'lowU', high: false, signed: false},
  {name: 'highU', high: true, signed: false},
];

function load(index) {
  return [...wasmI32Const(index * 16), kSimdPrefix, kExprS128LoadMem, 4, 0];
}

// Each shape is a function body computing a vector from the vectors 0, 1 and
// 2, and the expected lane value for the lanes a0, a1, a2 of those vectors
// and the products m12 = v1 * v2 and m11 = v1 * v1.
function shapes(config, mul) {
  const add = SimdInstr(config.add);
  const shl = (shift = 1) => [...wasmI32Const(shift), ...SimdInstr(config.shl)];
  const get = [kExprLocalGet, 0];
  const tee = [kExprLocalTee, 0];
  return {
    add: {
      body: [...load(0), ...load(1), ...load(2), ...mul, ...add],
      expected: ({a0, m12}) => a0 + m12,
    },
    addCommuted: {
      body: [...load(1), ...load(2), ...mul, ...load(0), ...add],
      expected: ({a0, m12}) => a0 + m12,
    },
    doubled: {
      body: [...load(0), ...load(1), ...load(2), ...mul, ...shl(), ...add],
      expected: ({a0, m12}) => a0 + 2n * m12,
    },
    doubledCommutedWrappedShift: {
      body: [
        ...load(1), ...load(2), ...mul, ...shl(1 + config.bits), ...load(0),
        ...add
      ],
      expected: ({a0, m12}) => a0 + 2n * m12,
    },
    shiftedByTwo: {
      body: [...load(0), ...load(1), ...load(2), ...mul, ...shl(2), ...add],
      expected: ({a0, m12}) => a0 + 4n * m12,
    },
    doubledAccumulatorIsLeft: {
      body: [...load(1), ...tee, ...get, ...load(2), ...mul, ...shl(), ...add],
      expected: ({a1, m12}) => a1 + 2n * m12,
    },
    doubledAccumulatorIsRight: {
      body: [...load(2), ...tee, ...load(1), ...get, ...mul, ...shl(), ...add],
      expected: ({a2, m12}) => a2 + 2n * m12,
    },
    doubledAccumulatorIsBoth: {
      body: [...load(1), ...tee, ...get, ...get, ...mul, ...shl(), ...add],
      expected: ({a1, m11}) => a1 + 2n * m11,
    },
    doubledAccumulatorStaysLive: {
      body: [
        ...load(0), ...tee, ...load(1), ...load(2), ...mul, ...shl(), ...add,
        ...get, ...add
      ],
      expected: ({a0, m12}) => 2n * a0 + 2n * m12,
    },
    doubledProductHasOtherUse: {
      body: [
        ...load(0), ...load(1), ...load(2), ...mul, ...tee, ...shl(), ...add,
        ...get, ...add
      ],
      expected: ({a0, m12}) => a0 + 3n * m12,
    },
    selfAdded: {
      body: [...load(1), ...load(2), ...mul, ...tee, ...get, ...add],
      expected: ({m12}) => 2n * m12,
    },
    doubledSelfAdded: {
      body: [...load(1), ...load(2), ...mul, ...shl(), ...tee, ...get, ...add],
      expected: ({m12}) => 4n * m12,
    },
  };
}

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
builder.exportMemoryAs('memory');
for (const config of kLaneConfigs) {
  for (const kind of kMulKinds) {
    const mul = SimdInstr(config[kind.name]);
    for (const [name, shape] of Object.entries(shapes(config, mul))) {
      builder.addFunction(`${name}_${kind.name}_${config.bits}`, kSig_v_v)
          .addLocals(kWasmS128, 1)
          .addBody([
            ...wasmI32Const(kOutOffset), ...shape.body,
            kSimdPrefix, kExprS128StoreMem, 4, 0
          ])
          .exportFunc();
    }
  }
}
const instance = builder.instantiate();
const view = new DataView(instance.exports.memory.buffer);

function readLane(offset, bits, lane, signed) {
  const at = offset + lane * bits / 8;
  switch (bits) {
    case 8:
      return BigInt(signed ? view.getInt8(at) : view.getUint8(at));
    case 16:
      return BigInt(
          signed ? view.getInt16(at, true) : view.getUint16(at, true));
    case 32:
      return BigInt(
          signed ? view.getInt32(at, true) : view.getUint32(at, true));
    case 64:
      return signed ? view.getBigInt64(at, true) : view.getBigUint64(at, true);
  }
}

const kInputs = [
  // All ones.
  i => 0xFF,
  // Minimal and maximal signed values for every lane size.
  i => [0x00, 0x00, 0x00, 0x80, 0xFF, 0xFF, 0xFF, 0x7F][i % 8],
  i => [0x00, 0x80, 0xFF, 0x7F][i % 4],
  i => [0x80, 0x7F][i % 2],
  // Distinct values in all lanes.
  i => i * 29 + 0x71 ^ i << 4,
];

function checkAll() {
  for (const input of kInputs) {
    for (let i = 0; i < 48; ++i) view.setUint8(i, input(i) & 0xFF);
    for (const config of kLaneConfigs) {
      const lanes = 128 / config.bits;
      for (const kind of kMulKinds) {
        const mul = SimdInstr(config[kind.name]);
        for (const [name, shape] of Object.entries(shapes(config, mul))) {
          const fullName = `${name}_${kind.name}_${config.bits}`;
          instance.exports[fullName]();
          for (let lane = 0; lane < lanes; ++lane) {
            const wide = v => readLane(v * 16, config.bits, lane, false);
            const narrow = v => readLane(
                v * 16, config.bits / 2, lane + (kind.high ? lanes : 0),
                kind.signed);
            const expected = shape.expected({
              a0: wide(0),
              a1: wide(1),
              a2: wide(2),
              m12: narrow(1) * narrow(2),
              m11: narrow(1) * narrow(1),
            });
            assertEquals(
                BigInt.asUintN(config.bits, expected),
                readLane(kOutOffset, config.bits, lane, false),
                `${fullName} lane ${lane}`);
          }
        }
      }
    }
  }
}

checkAll();
// The fused instructions are only selected by the optimizing tier.
for (const fn of Object.values(instance.exports)) {
  if (typeof fn === 'function') %WasmTierUpFunction(fn);
}
checkAll();

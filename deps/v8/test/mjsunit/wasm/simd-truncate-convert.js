// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');
d8.file.execute('test/mjsunit/value-helper.js');

// Test truncating SIMD conversions when saturation is not required.

const TruncateConfigs = [
  {
    laneBits: 16,
    narrowBits: 8,

    values: [...int16_array, 0x017f, 0x0180, 0xff80],
    narrowS: kExprI8x16SConvertI16x8,
    narrowU: kExprI8x16UConvertI16x8,

    shl: kExprI16x8Shl,
    shrS: kExprI16x8ShrS,
    shrU: kExprI16x8ShrU,
  },
  {
    laneBits: 32,
    narrowBits: 16,

    values: [...int32_array, 0x00017fff, 0x00018000, 0xffff8000],
    narrowS: kExprI16x8SConvertI32x4,
    narrowU: kExprI16x8UConvertI32x4,

    shl: kExprI32x4Shl,
    shrS: kExprI32x4ShrS,
    shrU: kExprI32x4ShrU,
  },
];

// Two input vectors at offsets 0 and 16, followed by the result at offset 32.
const left = [...wasmI32Const(0), ...SimdInstr(kExprS128LoadMem), 0, 0];
const right = [...wasmI32Const(16), ...SimdInstr(kExprS128LoadMem), 0, 0];
const resultOffset = 32;

// Apply Shr{S,U}(v, shr) and Shr{S,U}(Shl(v, shl), shr) to both inputs.
// For signed i16 -> i8, (x << 8) >> 8 preserves the low byte.
// (x << 8) >> 9 also fits in i8 but changes the low byte.
function shiftCase(config, {signed, shl, shr, arithmetic = signed}) {
  const {laneBits, values} = config;
  let name = signed ? 'narrowS' : 'narrowU';
  const shifts = [];
  if (shl !== undefined) {
    name += `_shl${shl}`;
    shifts.push(...wasmI32Const(shl), ...SimdInstr(config.shl));
  }
  name += `_${arithmetic ? 'shrS' : 'shrU'}${shr}`;
  shifts.push(...wasmI32Const(shr),
              ...SimdInstr(arithmetic ? config.shrS : config.shrU));

  const leftAmount = BigInt((shl ?? 0) & (laneBits - 1));
  const rightAmount = BigInt(shr & (laneBits - 1));
  const interpret = arithmetic ? BigInt.asIntN : BigInt.asUintN;
  const shifted = [];
  for (const value of values) {
    const lane = interpret(laneBits, BigInt(value) << leftAmount);
    shifted.push(lane >> rightAmount);
  }
  return {
    name,
    signed,
    low: [...left, ...shifts],
    high: [...right, ...shifts],
    lowValues: shifted,
    highValues: shifted,
  };
}

// In the patterns below, (w, n) = (16, 8) or (32, 16) are the lane widths
// before and after narrowing.

// Shift(v) = Shr{S,U}(v, n) | Shr{S,U}(Shl(v, n), n)
//   Narrow{S,U}(Shift(x), Shift(y) | zero | nonzero | y)
//   Narrow{S,U}(x | zero, Shift(y))
function addShiftTests(config, cases, signed) {
  const {laneBits, narrowBits, values} = config;
  const zero = wasmS128Const(new Array(16).fill(0));
  const nonzero = wasmS128Const(new Array(16).fill(1));
  const constant = laneBits === 16 ? 0x0101 : 0x01010101;

  const pairs = [
    shiftCase(config, {signed, shr: narrowBits}),
    shiftCase(config, {signed, shl: narrowBits, shr: narrowBits}),
  ];
  for (const pair of pairs) {
    cases.push(pair);

    // A zero input clears its half of the result (left = low, right = high).
    cases.push({
      ...pair, name: pair.name + '_zero',
      high: zero, highValues: new Array(values.length).fill(0),
    });
    cases.push({
      ...pair, name: pair.name + '_zero_low',
      low: zero, lowValues: new Array(values.length).fill(0),
    });

    // NarrowU(ShrU(x, 8), 0x0101) must clamp the upper lanes to 0xff.
    cases.push({
      ...pair, name: pair.name + '_nonzero',
      high: nonzero, highValues: new Array(values.length).fill(constant),
    });

    // An unshifted input can still require saturation on either side.
    cases.push({
      ...pair, name: pair.name + '_left_only', high: right, highValues: values,
    });
    cases.push({
      ...pair, name: pair.name + '_right_only', low: left, lowValues: values,
    });
  }

  // Narrow{S,U}(Shr{S,U}(Shl(x, shl), shr), Shr{S,U}(Shl(y, shl), shr))
  //   (shl, shr) = (n-1, n) | (w+n, n) | (n, -n) | (n, n+1)
  // Shifting by n modulo w in both directions preserves the low n bits.
  const shiftPairs = [
    [narrowBits - 1, narrowBits],
    [laneBits + narrowBits, narrowBits],
    [narrowBits, -narrowBits],
    [narrowBits, narrowBits + 1],
  ];
  for (const [shl, shr] of shiftPairs) {
    cases.push(shiftCase(config, {signed, shl, shr}));
  }

  // Narrow{S,U}(Shr{S,U}(x, shr), Shr{S,U}(y, shr))
  //   shr = 0 | n-1 | n+1 | w-1 | w | w+n | -n
  // A right shift by less than n bits can still require saturation.
  const rightShifts = [
    0, narrowBits - 1, narrowBits + 1,
    laneBits - 1, laneBits, laneBits + narrowBits, -narrowBits,
  ];
  for (const shr of rightShifts) {
    cases.push(shiftCase(config, {signed, shr}));
  }

  // NarrowS(ShrU(x, shr), ShrU(y, shr)) | NarrowU(ShrS(x, shr), ShrS(y, shr))
  //   shr = n | n+1
  // NarrowU(ShrS(-1, 9), ...) must clamp -1 to 0.
  for (const shr of [narrowBits, narrowBits + 1]) {
    cases.push(shiftCase(config, {signed, shr, arithmetic: !signed}));
  }
}

function buildModule(config, cases) {
  const builder = new WasmModuleBuilder();
  builder.addMemory(1, 1);
  builder.exportMemoryAs('memory');
  for (const {name, signed, low, high} of cases) {
    builder.addFunction(name, kSig_v_v)
        .addBody([
          ...wasmI32Const(resultOffset),
          ...low,
          ...high,
          ...SimdInstr(signed ? config.narrowS : config.narrowU),
          ...SimdInstr(kExprS128StoreMem), 0, 0,
        ])
        .exportFunc();
  }
  return builder.instantiate().exports;
}

function expectedLanes(config, signed, values) {
  const {laneBits, narrowBits} = config;
  const limit = 2 ** (signed ? narrowBits - 1 : narrowBits);
  const min = signed ? -limit : 0;
  const expected = [];
  for (const value of values) {
    // Both narrowing conversions interpret the source lanes as signed.
    const source = Number(BigInt.asIntN(laneBits, BigInt(value)));
    const saturated = Math.max(min, Math.min(limit - 1, source));
    expected.push(Number(BigInt.asIntN(narrowBits, BigInt(saturated))));
  }
  return expected;
}

function runTests(config, cases) {
  const {laneBits, narrowBits, values} = config;
  const wasm = buildModule(config, cases);
  const inputs = new DataView(wasm.memory.buffer, 0, resultOffset);
  const output = new DataView(wasm.memory.buffer, resultOffset, 16);
  const outputBytes = new Uint8Array(wasm.memory.buffer, resultOffset, 16);
  const lanes = 128 / narrowBits;
  for (const test of cases) {
    test.expectedLow = expectedLanes(config, test.signed, test.lowValues);
    test.expectedHigh = test.lowValues === test.highValues
        ? test.expectedLow
        : expectedLanes(config, test.signed, test.highValues);
  }

  // Rotate each value through every lane to expose lane reordering.
  for (let i = 0; i < values.length; ++i) {
    for (let lane = 0; lane < lanes; ++lane) {
      const value = values[(i + lane) % values.length];
      if (laneBits === 16) {
        inputs.setInt16(lane * 2, value, true);
      } else {
        inputs.setInt32(lane * 4, value, true);
      }
    }
    for (const {name, expectedLow, expectedHigh} of cases) {
      outputBytes.fill(0xaa);
      wasm[name]();
      for (let lane = 0; lane < lanes; ++lane) {
        const expected = lane < lanes / 2 ? expectedLow : expectedHigh;
        const actual = narrowBits === 8 ? output.getInt8(lane)
                                        : output.getInt16(lane * 2, true);
        assertEquals(expected[(i + lane) % values.length], actual, name);
      }
    }
  }
}

for (const config of TruncateConfigs) {
  const cases = [];
  for (const signed of [false, true]) {
    addShiftTests(config, cases, signed);
  }
  runTests(config, cases);
}

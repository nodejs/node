// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');
d8.file.execute('test/mjsunit/value-helper.js');

// Test narrowing right-shifted SIMD sums and differences with saturating
// conversions.

const configs = [
  {
    laneBits: 16,
    values: int16_array,
    type: kWasmI32,
    splat: kExprI16x8Splat,
    extract: kExprI8x16ExtractLaneS,
    add: kExprI16x8Add,
    sub: kExprI16x8Sub,
    shrS: kExprI16x8ShrS,
    shrU: kExprI16x8ShrU,
    narrowS: kExprI8x16SConvertI16x8,
    narrowU: kExprI8x16UConvertI16x8
  },
  {
    laneBits: 32,
    values: int32_array,
    type: kWasmI32,
    splat: kExprI32x4Splat,
    extract: kExprI16x8ExtractLaneS,
    add: kExprI32x4Add,
    sub: kExprI32x4Sub,
    shrS: kExprI32x4ShrS,
    shrU: kExprI32x4ShrU,
    narrowS: kExprI16x8SConvertI32x4,
    narrowU: kExprI16x8UConvertI32x4
  },
];

function addConvertCase(config, testAdd, arithmeticShift, lane) {
  const builder = new WasmModuleBuilder();
  const {type, splat, extract, laneBits} = config;
  const binop = testAdd ? config.add : config.sub;
  const shift = arithmeticShift ? config.shrS : config.shrU;

  builder.addFunction(
      'convert', makeSig([type, type, type, type], [kWasmI32]))
      .addBody([
        kExprLocalGet, 0,
        ...SimdInstr(splat),
        kExprLocalGet, 1,
        ...SimdInstr(splat),
        ...SimdInstr(binop),
        ...wasmI32Const(laneBits / 2),
        ...SimdInstr(shift),
        kExprLocalGet, 2,
        ...SimdInstr(splat),
        kExprLocalGet, 3,
        ...SimdInstr(splat),
        ...SimdInstr(binop),
        ...wasmI32Const(laneBits / 2),
        ...SimdInstr(shift),
        ...SimdInstr(arithmeticShift ? config.narrowS : config.narrowU),
        ...SimdInstr(extract), lane,
      ])
      .exportFunc();

  const wasm = builder.instantiate().exports;
  testResults(config, testAdd, (left, right, expected) => {
    assertEquals(expected, wasm.convert(left, right, left, right));
  });
}

function addConvertCaseHalf(config, testAdd, arithmeticShift) {
  const builder = new WasmModuleBuilder();
  const {splat, laneBits} = config;
  const binop = testAdd ? config.add : config.sub;
  const shift = arithmeticShift ? config.shrS : config.shrU;
  const narrowBits = laneBits / 2;
  builder.addMemory(1, 1);
  builder.exportMemoryAs('memory');
  builder.addFunction('convert', kSig_v_ii)
      .addBody([
        ...wasmI32Const(0),
        kExprLocalGet, 0,
        ...SimdInstr(splat),
        kExprLocalGet, 1,
        ...SimdInstr(splat),
        ...SimdInstr(binop),
        ...wasmI32Const(narrowBits),
        ...SimdInstr(shift),
        ...wasmS128Const(new Array(16).fill(0)),
        ...SimdInstr(arithmeticShift ? config.narrowS : config.narrowU),
        ...SimdInstr(kExprS128StoreMem), 0, 0,
      ])
      .exportFunc();

  const wasm = builder.instantiate().exports;
  const lanesPerHalf = 128 / laneBits;
  const view = new DataView(wasm.memory.buffer, 0, 16);
  const bytes = new Uint8Array(wasm.memory.buffer, 0, 16);
  const readLane = narrowBits === 8 ? i => view.getInt8(i)
                                    : i => view.getInt16(i * 2, true);

  testResults(config, testAdd, (left, right, expected) => {
    bytes.fill(0xaa);
    wasm.convert(left, right);
    for (let i = 0; i < lanesPerHalf; ++i) {
      assertEquals(expected, readLane(i));
    }
    assertEquals(0n, view.getBigUint64(8, true));  // Upper 64 bits.
  });
}

function testResults(config, testAdd, checkResult) {
  const narrowBits = config.laneBits / 2;
  for (const left of config.values) {
    for (const right of config.values) {
      const result = testAdd ? BigInt(left) + BigInt(right)
                             : BigInt(left) - BigInt(right);
      const value = BigInt.asUintN(config.laneBits, result);
      const shifted = value >> BigInt(narrowBits);
      const expected = Number(BigInt.asIntN(narrowBits, shifted));
      checkResult(left, right, expected);
    }
  }
}

for (const config of configs) {
  for (const testAdd of [false, true]) {
    for (const arithmeticShift of [false, true]) {
      addConvertCaseHalf(config, testAdd, arithmeticShift);
      addConvertCase(config, testAdd, arithmeticShift, 0);
      addConvertCase(config, testAdd, arithmeticShift, 128 / config.laneBits);
    }
  }
}

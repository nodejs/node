// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Verify Liftoff and TurboFan agree on i32x4.dot_i8x16_i7x16_add_s when
// pairwise int16 sums overflow (e.g., (-128)*(-128) + (-128)*(-128) = 32768),
// exercising ARM64 DOTPROD (SDOT) and Liftoff register-aliasing cases.
const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
builder.exportMemoryAs('mem');

// Memory layout:
//   [0..15]  lhs
//   [16..31] rhs
//   [32..47] acc
//   [48..63] result
//   [64..79] preserved input (to verify non-clobbering when live)
const kLhsOffset = 0;
const kRhsOffset = 16;
const kAccOffset = 32;
const kOutOffset = 48;
const kLiveOffset = 64;

const zeroVec = wasmS128Const(new Array(16).fill(0));

function loadVec(offset) {
  return [...wasmI32Const(offset), kSimdPrefix, kExprS128LoadMem, 0, 0];
}

// 1. Fresh accumulator (not live elsewhere -> Liftoff reuses dst == acc).
builder.addFunction('dotFreshAcc', kSig_v_v)
    .addLocals(kWasmS128, 2)
    .addBody([
      ...loadVec(kLhsOffset), kExprLocalSet, 0,
      ...loadVec(kRhsOffset), kExprLocalSet, 1,
      kExprI32Const, kOutOffset,
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      ...loadVec(kAccOffset),
      kSimdPrefix, ...kExprI32x4DotI8x16I7x16AddS,
      kSimdPrefix, kExprS128StoreMem, 0, 0,
    ])
    .exportFunc();

// 2. Live accumulator (Liftoff must allocate dst != acc and preserve acc).
builder.addFunction('dotLiveAcc', kSig_v_v)
    .addLocals(kWasmS128, 3)
    .addBody([
      ...loadVec(kLhsOffset), kExprLocalSet, 0,
      ...loadVec(kRhsOffset), kExprLocalSet, 1,
      ...loadVec(kAccOffset), kExprLocalSet, 2,
      kExprI32Const, kOutOffset,
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprLocalGet, 2,
      kSimdPrefix, ...kExprI32x4DotI8x16I7x16AddS,
      kSimdPrefix, kExprS128StoreMem, 0, 0,
      ...wasmI32Const(kLiveOffset),
      kExprLocalGet, 2,
      kSimdPrefix, kExprS128StoreMem, 0, 0,
    ])
    .exportFunc();

// 3. acc aliases lhs, with local overwritten so is_free(acc) holds after pop.
builder.addFunction('dotAliasAccLhs', kSig_v_v)
    .addLocals(kWasmS128, 2)
    .addBody([
      ...loadVec(kLhsOffset), kExprLocalSet, 0,
      ...loadVec(kRhsOffset), kExprLocalSet, 1,
      kExprI32Const, kOutOffset,
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprLocalGet, 0,
      ...zeroVec, kExprLocalSet, 0,
      kSimdPrefix, ...kExprI32x4DotI8x16I7x16AddS,
      kSimdPrefix, kExprS128StoreMem, 0, 0,
    ])
    .exportFunc();

// 4. acc aliases rhs, with local overwritten so is_free(acc) holds after pop.
builder.addFunction('dotAliasAccRhs', kSig_v_v)
    .addLocals(kWasmS128, 2)
    .addBody([
      ...loadVec(kLhsOffset), kExprLocalSet, 0,
      ...loadVec(kRhsOffset), kExprLocalSet, 1,
      kExprI32Const, kOutOffset,
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprLocalGet, 1,
      ...zeroVec, kExprLocalSet, 1,
      kSimdPrefix, ...kExprI32x4DotI8x16I7x16AddS,
      kSimdPrefix, kExprS128StoreMem, 0, 0,
    ])
    .exportFunc();

// 5. lhs aliases rhs with fresh acc (dst == acc, lhs == rhs).
builder.addFunction('dotAliasLhsRhs', kSig_v_v)
    .addLocals(kWasmS128, 1)
    .addBody([
      ...loadVec(kLhsOffset), kExprLocalSet, 0,
      kExprI32Const, kOutOffset,
      kExprLocalGet, 0,
      kExprLocalGet, 0,
      ...loadVec(kAccOffset),
      kSimdPrefix, ...kExprI32x4DotI8x16I7x16AddS,
      kSimdPrefix, kExprS128StoreMem, 0, 0,
    ])
    .exportFunc();

// 6. All three operands alias, with local overwritten so is_free(acc) holds.
builder.addFunction('dotAliasAll', kSig_v_v)
    .addLocals(kWasmS128, 1)
    .addBody([
      ...loadVec(kLhsOffset), kExprLocalSet, 0,
      kExprI32Const, kOutOffset,
      kExprLocalGet, 0,
      kExprLocalGet, 0,
      kExprLocalGet, 0,
      ...zeroVec, kExprLocalSet, 0,
      kSimdPrefix, ...kExprI32x4DotI8x16I7x16AddS,
      kSimdPrefix, kExprS128StoreMem, 0, 0,
    ])
    .exportFunc();

const instance = builder.instantiate();
const i8 = new Int8Array(instance.exports.mem.buffer);
const i32 = new Int32Array(instance.exports.mem.buffer);

const splatM128 = new Array(16).fill(-128);
// Covers all four combinations of pairwise int16 overflow across the 4 lanes.
const mixedOverflowRhs = [
  -128, -128, -128, -128, -128, -128, -1, -1,
  -1, -1, -128, -128, -1, -1, -1, -1,
];
const accValues = [
  [0, 0, 0, 0],
  [10, -20, 30, -40],
  [0x7fffffff, -0x80000000, -1, 1],
];

const funcs = [
  {name: 'dotFreshAcc', checkLiveAcc: false},
  {name: 'dotLiveAcc', checkLiveAcc: true},
  {name: 'dotAliasAccLhs', checkLiveAcc: false},
  {name: 'dotAliasAccRhs', checkLiveAcc: false},
  {name: 'dotAliasLhsRhs', checkLiveAcc: false},
  {name: 'dotAliasAll', checkLiveAcc: false},
];

for (const {name, checkLiveAcc} of funcs) {
  const fn = instance.exports[name];
  const run = (acc) => {
    i8.set(splatM128, kLhsOffset);
    i8.set(mixedOverflowRhs, kRhsOffset);
    i32.set(acc, kAccOffset / 4);
    i32.fill(0, kOutOffset / 4, (kLiveOffset + 16) / 4);
    fn();
    const out = Array.from(i32.subarray(kOutOffset / 4, kOutOffset / 4 + 4));
    if (checkLiveAcc) {
      const actualLive =
          Array.from(i32.subarray(kLiveOffset / 4, kLiveOffset / 4 + 4));
      assertEquals(acc, actualLive, `${name} clobbered live acc`);
    }
    return out;
  };

  const liftoffResults = accValues.map(run);
  %WasmTierUpFunction(fn);
  const turbofanResults = accValues.map(run);
  assertEquals(turbofanResults, liftoffResults, `${name} tier mismatch`);
}

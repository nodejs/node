// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --no-liftoff

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Shuffles that only select from one input.
const kSwizzles = [
  ['zip1', [0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7]],
  ['zip2', [8, 9, 8, 9, 10, 11, 10, 11, 12, 13, 12, 13, 14, 15, 14, 15]],
  ['uzp1', [0, 1, 2, 3, 8, 9, 10, 11, 0, 1, 2, 3, 8, 9, 10, 11]],
  ['uzp2', [1, 3, 5, 7, 9, 11, 13, 15, 1, 3, 5, 7, 9, 11, 13, 15]],
  ['trn1', [0, 1, 0, 1, 4, 5, 4, 5, 8, 9, 8, 9, 12, 13, 12, 13]],
  ['trn2', [1, 1, 3, 3, 5, 5, 7, 7, 9, 9, 11, 11, 13, 13, 15, 15]],
  ['second_input', [0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23]],
  ['uzp1_and_splat', [0, 2, 4, 6, 0, 2, 4, 6, 15, 15, 15, 15, 15, 15, 15, 15]],
  ['deinterleave', [0, 4, 8, 12, 0, 4, 8, 12, 1, 5, 9, 13, 1, 5, 9, 13]],
];

// The sign extensions only demand the low 8 or 4 bytes of the shuffle.
const kWidths = [
  ['', []],
  ['_low8', SimdInstr(kExprI16x8SConvertI8x16Low)],
  ['_low4', [
    ...SimdInstr(kExprI16x8SConvertI8x16Low),
    ...SimdInstr(kExprI32x4SConvertI16x8Low)
  ]],
];

const kInput = [0x00, 0x01, 0x7e, 0x7f, 0x80, 0x81, 0xfe, 0xff,
                0x10, 0x20, 0x33, 0x44, 0x90, 0xa0, 0x55, 0xaa];
const kOther = [0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xa9, 0x98, 0x87,
                0x76, 0x65, 0x54, 0x43, 0x32, 0x21, 0x1f, 0x0e];

function Shuffle(a, b, mask) {
  return mask.map(i => i < 16 ? a[i] : b[i - 16]);
}

function SignExtendLow(bytes, lanes) {
  const result = new Uint8Array(16);
  const view = new DataView(result.buffer);
  for (let i = 0; i < lanes; ++i) {
    const value = (bytes[i] << 24) >> 24;
    if (lanes == 8) {
      view.setInt16(2 * i, value, true);
    } else {
      view.setInt32(4 * i, value, true);
    }
  }
  return Array.from(result);
}

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
builder.exportMemoryAs('memory');

// Each function shuffles the vector at address 0 with either itself or the
// vector at address 16, and stores the result at address 32.
function AddShuffle(name, same_input, mask, suffix) {
  const rhs = same_input ?
      [kExprLocalGet, 0] :
      [kExprI32Const, 16, ...SimdInstr(kExprS128LoadMem), 0, 0];
  builder.addFunction(name, kSig_v_v)
      .addLocals(kWasmS128, 1)
      .addBody([
        kExprI32Const, 32,
        kExprI32Const, 0, ...SimdInstr(kExprS128LoadMem), 0, 0,
        kExprLocalTee, 0,
        ...rhs,
        ...SimdInstr(kExprI8x16Shuffle), ...mask,
        ...suffix,
        ...SimdInstr(kExprS128StoreMem), 0, 0,
      ])
      .exportFunc();
}

for (const [name, mask] of kSwizzles) {
  for (const [width, suffix] of kWidths) {
    AddShuffle(name + width, true, mask, suffix);
  }
}
// Distinct inputs of which only the second is selected from.
const kSecondOnly = kSwizzles[0][1].map(i => i + 16);
AddShuffle('second_only', false, kSecondOnly, []);

const instance = builder.instantiate();
const memory = new Uint8Array(instance.exports.memory.buffer);
memory.set(kInput, 0);
memory.set(kOther, 16);

function Run(name) {
  instance.exports[name]();
  return Array.from(memory.subarray(32, 48));
}

for (const [name, mask] of kSwizzles) {
  const expected = Shuffle(kInput, kInput, mask);
  assertEquals(expected, Run(name), name);
  assertEquals(SignExtendLow(expected, 8), Run(name + '_low8'), name);
  assertEquals(SignExtendLow(expected, 4), Run(name + '_low4'), name);
}
assertEquals(Shuffle(kInput, kOther, kSecondOnly), Run('second_only'));

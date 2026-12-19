// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wasmfx --wasm-growable-stacks --stack-size=64

// Encode the module directly without loading wasm-module-builder.js so central
// stack headroom under --stack-size=64 stays ample on ASan/MSan/Debug builds.
function uleb(v) {
  const out = [];
  do {
    let b = v & 0x7f;
    v >>>= 7;
    if (v !== 0) b |= 0x80;
    out.push(b);
  } while (v !== 0);
  return out;
}

function section(id, payload) {
  return [id, ...uleb(payload.length), ...payload];
}

(function TestLargeEntryWrapperExceedingStackSizeThrowsRangeError() {
  const kNumI64Params = 100;
  const kNumS128Params = 900;  // ~15.2 KB arg_buffer + ~15.1 KB outgoing slots
  const kNumReturns = 500;     // ~8 KB result_buffer + ~8 KB return slots
  const kWasmI64 = 0x7e;
  const kWasmS128 = 0x7b;

  // type 0: func (i64 x 100, v128 x 900) -> (v128 x 500)
  // type 1: cont 0
  // type 2: func () -> ()
  const type0 = [
    0x60,
    ...uleb(kNumI64Params + kNumS128Params),
    ...new Array(kNumI64Params).fill(kWasmI64),
    ...new Array(kNumS128Params).fill(kWasmS128),
    ...uleb(kNumReturns), ...new Array(kNumReturns).fill(kWasmS128),
  ];
  const typeSection = section(1, [
    0x03,
    ...type0,
    0x5d, 0x00,
    0x60, 0x00, 0x00,
  ]);
  const funcSection = section(3, [0x02, 0x00, 0x02]);
  const exportSection = section(7, [
    0x01, 0x09,
    0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x5f, 0x62, 0x69, 0x67,  // "alloc_big"
    0x00, 0x01,
  ]);
  const elemSection = section(9, [0x01, 0x03, 0x00, 0x01, 0x00]);
  // func 0: unreachable; func 1: ref.func 0, cont.new 1, drop
  const codeSection = section(10, [
    0x02,
    0x03, 0x00, 0x00, 0x0b,
    0x07, 0x00, 0xd2, 0x00, 0xe0, 0x01, 0x1a, 0x0b,
  ]);

  const bytes = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...typeSection,
    ...funcSection,
    ...exportSection,
    ...elemSection,
    ...codeSection,
  ]);
  const instance = new WebAssembly.Instance(new WebAssembly.Module(bytes));

  // Even on 64 KB allocation-granularity platforms (Windows), ~56.5 KB usable +
  // 20.5 KB margin (~77 KB) exceeds RoundUp(64 KB, 64 KB) = 64 KB only when all
  // three components (arg_buffer, wrapper frame, and outgoing parameter slots,
  // each >= 15 KB) are accounted for, and must throw RangeError.
  assertThrows(
      () => instance.exports.alloc_big(), RangeError,
      /Maximum call stack size exceeded/);
})();

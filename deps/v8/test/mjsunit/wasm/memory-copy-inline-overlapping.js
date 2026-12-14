// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

function TestInlineMemoryCopy(memory64) {
  const builder = new WasmModuleBuilder();
  if (memory64) {
    builder.addMemory64(1, 1);
  } else {
    builder.addMemory(1, 1);
  }
  builder.exportMemoryAs('memory');
  const address_type = memory64 ? kWasmI64 : kWasmI32;
  const address_const = memory64 ? wasmI64Const : wasmI32Const;
  const address = memory64 ? BigInt : Number;
  // 0: Empty copy.
  // 1, 3, 7, 8 and 15: Narrow lane transfers.
  // 16: Complete vector.
  // 17, 31, 63: Overlapping stores.
  // 112 and 113: To test original inline limit.
  // 255, 256 and 257: Around test's limit of 256.
  const sizes = [0, 1, 3, 7, 8, 15, 16, 17, 31, 63, 112, 113, 255, 256, 257];
  for (const size of sizes) {
    builder
        .addFunction('copy' + size, makeSig([address_type, address_type], []))
        .addBody([
          kExprLocalGet, 0, kExprLocalGet, 1, ...address_const(size),
          kNumericPrefix, kExprMemoryCopy, 0, 0
        ])
        .exportFunc();
  }
  const instance = builder.instantiate();
  const array = new Uint8Array(instance.exports.memory.buffer);
  const initial = Uint8Array.from(array, (_, i) => (i * 37 + (i >> 8)) & 0xff);

  for (const size of sizes) {
    const copy = instance.exports['copy' + size];
    const test_cases = [
      {dst: 65, src: 512}, // Separate ranges; ordinary copy.
      {dst: 65, src: 64}, // Test early stores don't overwrite bytes used later.
      {dst: 64, src: 65}, // Tests no overwriting but when the source is after.
      {dst: 64, src: 64}, // Memory should not be changed.
      {dst: kPageSize - size, src: 64}, // Catches storing beyond the boundary.
      {dst: 64, src: kPageSize - size}, // Catches reading beyond the boundary.
    ];
    for (const {dst, src} of test_cases) {
      array.set(initial);
      const expected = initial.slice();
      expected.copyWithin(dst, src, src + size);
      copy(address(dst), address(src));
      assertEquals(
          expected, array,
          `memory64=${memory64}, size=${size}, dst=${dst}, src=${src}`);
    }

    // Check both ranges before writing.
    const out_of_bounds = kPageSize - size + 1;
    array.set(initial);
    assertTraps(
        kTrapMemOutOfBounds, () => copy(address(64), address(out_of_bounds)));
    assertEquals(initial, array);
    assertTraps(
        kTrapMemOutOfBounds, () => copy(address(out_of_bounds), address(64)));
    assertEquals(initial, array);
  }
}

TestInlineMemoryCopy(false);
TestInlineMemoryCopy(true);

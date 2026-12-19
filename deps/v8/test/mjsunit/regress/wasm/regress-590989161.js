// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

(function TestLiftoffAtomicNotifyAliasedOperands() {
  const memory = new WebAssembly.Memory({initial: 1, maximum: 1, shared: true});
  const i32a = new Int32Array(memory.buffer);

  const builder = new WasmModuleBuilder();
  builder.addImportedMemory('m', 'memory', 1, 1, true);

  // Aliased index and count (dead local) with non-zero offset.
  builder.addFunction('notify_alias_offset', kSig_i_i)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprI32Const, 0,
        kExprLocalSet, 0,
        kAtomicPrefix, kExprAtomicNotify, /* alignment */ 2, /* offset */ 4,
      ])
      .exportFunc();

  // Aliased index and count (dead local) with zero offset.
  builder.addFunction('notify_alias_zero_offset', kSig_i_i)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprI32Const, 0,
        kExprLocalSet, 0,
        kAtomicPrefix, kExprAtomicNotify, /* alignment */ 2, /* offset */ 0,
      ])
      .exportFunc();

  // Aliased index and count where the local remains live after notify.
  builder.addFunction('notify_alias_live_local', kSig_i_i)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kAtomicPrefix, kExprAtomicNotify, /* alignment */ 2, /* offset */ 0,
        kExprLocalGet, 0,
        kExprI32Add,
      ])
      .exportFunc();

  // Distinct index and count where index stays live with zero offset.
  builder.addFunction('notify_live_index', kSig_i_ii)
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kAtomicPrefix, kExprAtomicNotify, /* alignment */ 2, /* offset */ 0,
        kExprLocalGet, 0,
        kExprI32Add,
      ])
      .exportFunc();

  const instance = builder.instantiate({m: {memory}});

  // Case 1a: index = 0, offset = 4 -> byte offset 4; count = 0 -> wakes 0.
  for (let i = 0; i < 3; i++) {
    assertTrue(Atomics.waitAsync(i32a, 1, 0).async);
  }
  assertEquals(0, instance.exports.notify_alias_offset(0));
  assertEquals(3, Atomics.notify(i32a, 1));

  // Case 1b: index = 4, offset = 4 -> byte offset 8; count = 4 -> wakes 4 of 5.
  for (let i = 0; i < 5; i++) {
    assertTrue(Atomics.waitAsync(i32a, 2, 0).async);
  }
  assertEquals(4, instance.exports.notify_alias_offset(4));
  assertEquals(1, Atomics.notify(i32a, 2));

  // Case 2: index = 0, offset = 0 -> byte offset 0; count = 0 -> wakes 0.
  for (let i = 0; i < 3; i++) {
    assertTrue(Atomics.waitAsync(i32a, 0, 0).async);
  }
  assertEquals(0, instance.exports.notify_alias_zero_offset(0));
  assertEquals(3, Atomics.notify(i32a, 0));

  // Case 3: index = 4, offset = 0 -> byte offset 4; count = 4 -> wakes 4 of 5.
  for (let i = 0; i < 5; i++) {
    assertTrue(Atomics.waitAsync(i32a, 1, 0).async);
  }
  assertEquals(4, instance.exports.notify_alias_zero_offset(4));
  assertEquals(1, Atomics.notify(i32a, 1));

  // Case 4: live local aliased as both index and count (index = 4, count = 4).
  for (let i = 0; i < 5; i++) {
    assertTrue(Atomics.waitAsync(i32a, 1, 0).async);
  }
  // woken (4) + preserved local 0 (4) == 8.
  assertEquals(8, instance.exports.notify_alias_live_local(4));
  assertEquals(1, Atomics.notify(i32a, 1));

  // Case 5: distinct live index with zero offset (index = 4, count = 1).
  for (let i = 0; i < 3; i++) {
    assertTrue(Atomics.waitAsync(i32a, 1, 0).async);
  }
  // woken (1) + preserved local 0 (4) == 5.
  assertEquals(5, instance.exports.notify_live_index(4, 1));
  assertEquals(2, Atomics.notify(i32a, 1));
})();

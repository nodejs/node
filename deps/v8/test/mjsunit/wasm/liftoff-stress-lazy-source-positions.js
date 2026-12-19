// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-gc --allow-natives-syntax --stress-lazy-source-positions
// Flags: --no-wasm-lazy-compilation --wasm-test-streaming

d8.file.execute('test/mjsunit/wasm/liftoff-lazy-source-positions.js');

// Exercise eager regeneration on unpublished WasmCode from streaming background
// compilation threads (and zero-metadata Liftoff functions without trapping
// instructions).
assertPromiseResult((async () => {
  const async_builder = new WasmModuleBuilder();
  for (let i = 0; i < 16; ++i) {
    async_builder.addFunction(`f${i}`, kSig_v_v)
        .addBody([kExprUnreachable])
        .exportFunc();
  }
  const async_bytes = async_builder.toBuffer();
  const module = await WebAssembly.compile(async_bytes);
  const instance = await WebAssembly.instantiate(module);
  for (let i = 0; i < 16; ++i) {
    const pos = getFrames(instance.exports[`f${i}`])[0].getPosition();
    assertEquals(kExprUnreachable, async_bytes[pos]);
  }
  gc();
})());

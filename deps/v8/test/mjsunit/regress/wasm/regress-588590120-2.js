// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-test-streaming

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const imp = {
  get mem() {
    const mem_props = {
      initial: 1,
      get maximum() {
        throw 'foo';
      },
    };
    return new WebAssembly.Memory(mem_props);
  },
};

const builder = new WasmModuleBuilder();
builder.addImportedMemory('env', 'mem');
builder.addFunction('f', kSig_v_v).addBody([]);
const buffer = builder.toBuffer();

for (let i = 0; i < 2; i++) {
  assertPromiseResult(
      WebAssembly.instantiateStreaming(buffer, {env: imp}), assertUnreachable,
      value => assertEquals('foo', value));
}

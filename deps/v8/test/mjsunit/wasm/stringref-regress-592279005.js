// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-stringref

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Enable the debugger so Debug::OnThrow observes the pending termination
// request and replaces the Wasm invalid-UTF-8 error with the termination
// exception before returning to Runtime_WasmStringNewWtf8.
d8.debugger.enable();

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
const terminate = builder.addImport('env', 'terminate', kSig_v_v);
builder.addFunction('main', kSig_v_v)
    .addBody([
      // Store an invalid UTF-8 byte (0xff) at memory offset 0.
      kExprI32Const, 0,
      ...wasmI32Const(0xff),
      kExprI32StoreMem8, 0, 0,
      // Schedule termination, then trigger invalid UTF-8 decoding.
      kExprCallFunction, terminate,
      kExprI32Const, 0,
      kExprI32Const, 1,
      ...GCInstr(kExprStringNewUtf8), 0,
      kExprDrop,
    ])
    .exportFunc();

const instance = builder.instantiate({env: {terminate: d8.terminate}});
instance.exports.main();

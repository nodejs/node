// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

let builder = new WasmModuleBuilder();
builder.addFunction("go", kSig_i_v)
    .addBody([kExprI32Const, 42])
    .exportFunc();
let maliciousBytes = builder.toBuffer();

// Realm 1 (Worker): Wasm compilation is enabled.
let workerScript = `
  const self = this;
  onmessage = function({data: bytes}) {
    self.postMessage(new WebAssembly.Module(bytes));
  };
`;

let worker = new Worker(workerScript, {type: 'string'});
worker.postMessage(maliciousBytes);

// Realm 2 (Main): Wasm codegen is disallowed (simulating CSP without 'wasm-unsafe-eval').
%DisallowWasmCodegen(true);

let eventData = worker.getMessage();
worker.terminate();

// 1. Synchronous instantiation: new WebAssembly.Instance(module)
assertThrows(
    () => new WebAssembly.Instance(eventData, {}).exports.go(),
    WebAssembly.CompileError);

// 2. Asynchronous instantiation: WebAssembly.instantiate(module)
assertPromiseResult(
    WebAssembly.instantiate(eventData, {}),
    assertUnreachable,
    (e) => assertInstanceof(e, WebAssembly.CompileError));

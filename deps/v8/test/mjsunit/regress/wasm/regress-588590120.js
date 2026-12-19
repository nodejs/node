// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-test-streaming --js-defer-import-eval

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

globalThis.onEval = function() {
  import(globalThis.mod_url);
  Realm.eval(0, '');
};

globalThis.mod_url =
    'data:text/javascript,globalThis.onEval(); export var x = 1;';

const builder = new WasmModuleBuilder();
builder.addImport('m', 'f', kSig_v_v);
builder.addFunction('main', kSig_v_v).addBody([]);
const wasmBytes = builder.toBuffer();

// Populate the NativeModuleCache so streaming hits the prefix cache.
new WebAssembly.Module(wasmBytes);

assertPromiseResult(
    import(
        `data:text/javascript,import defer * as ns from "${
            globalThis.mod_url}"; globalThis.ns = ns;`)
        .then(() => {
          return WebAssembly.instantiateStreaming(wasmBytes, {
            get m() {
              globalThis.ns.x;
              return {f() {}};
            },
          });
        }));

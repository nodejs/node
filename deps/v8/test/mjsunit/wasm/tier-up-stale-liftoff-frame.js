// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --wasm-dynamic-tiering --liftoff
// Flags: --wasm-tiering-budget=1000
// Start in Liftoff also in a second isolate (--isolates).
// Flags: --no-wasm-native-module-cache
// Tier-up has to finish in the background while the loop is running.
// Flags: --no-predictable

// A Liftoff activation that keeps running after its top-tier code was
// published must still handle interrupts (here: worker termination).

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
const check = builder.addImport('m', 'check', kSig_i_v);
builder.addFunction('loop', kSig_v_v)
    .addLocals(kWasmI32, 2)
    .addBody([
      ...wasmI32Const(1), kExprLocalSet, 1,
      kExprLoop, kWasmVoid,
        kExprLocalGet, 0, ...wasmI32Const(1), kExprI32Add, kExprLocalSet, 0,
        kExprLocalGet, 1,
        kExprIf, kWasmVoid,
          kExprLocalGet, 0, ...wasmI32Const(1023), kExprI32And, kExprI32Eqz,
          kExprIf, kWasmVoid,
            kExprCallFunction, check, kExprLocalSet, 1,
          kExprEnd,
        kExprEnd,
        kExprBr, 0,
      kExprEnd,
    ])
    .exportFunc();

function workerCode() {
  onmessage = function({data: bytes}) {
    let instance;
    let tiered_up = false;
    const check = () => {
      if (%IsLiftoffFunction(instance.exports.loop)) return 1;
      // Run one more round so that the budget is refilled for a stale frame
      // at least once before the termination request.
      if (!tiered_up) {
        tiered_up = true;
        return 1;
      }
      // Top-tier code exists; keep spinning in the Liftoff frame.
      postMessage('spinning');
      return 0;
    };
    instance = new WebAssembly.Instance(
        new WebAssembly.Module(bytes), {m: {check}});
    instance.exports.loop();
  };
}

const worker = new Worker(workerCode, {type: 'function'});
worker.postMessage(builder.toBuffer());
assertEquals('spinning', worker.getMessage());
worker.terminate();

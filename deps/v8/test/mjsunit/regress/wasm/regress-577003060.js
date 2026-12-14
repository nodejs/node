// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Regression test for lock-order inversion between
// {NativeModule::allocation_mutex_} and {WasmModule::type_feedback.mutex}:
// - Main thread: {TransitiveTypeFeedbackProcessor} holds {type_feedback.mutex}
//   and calls {NativeModule::Lookup} (acquiring {allocation_mutex_}) for
//   call_indirect feedback.
// - Worker / background compile: previously {UpdateWellKnownImports} (via
//   {RemoveCompiledCode}) and {PublishCodeLocked} held {allocation_mutex_}
//   while calling {AllowAnotherTopTierJob*} (acquiring {type_feedback.mutex}).

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
const sig_d_d = builder.addType(kSig_d_d);
const imp = builder.addImport('m', 'f', kSig_d_d);

// Many calls to the well-known import so TurboFan compilation of {callee}
// records assumptions about the import.
const body = [kExprLocalGet, 0];
for (let i = 0; i < 40; i++) {
  body.push(kExprCallFunction, imp);
}
const callee = builder.addFunction(undefined, kSig_d_d).addBody(body);

const table = builder.addTable(kWasmFuncRef, 1, 1);
builder.addActiveElementSegment(table.index, wasmI32Const(0), [callee.index]);

// A monomorphic call_indirect so processing type feedback calls
// {NativeModule::Lookup}. Use unnamed function + exportAs so no trailing
// 'name' section is emitted after custom section 's'.
builder.addFunction(undefined, kSig_v_i)
    .addBody([
      kExprLoop, kWasmVoid,
        ...wasmF64Const(0),
        kExprI32Const, 0,
        kExprCallIndirect, sig_d_d, table.index,
        kExprDrop,
        kExprLocalGet, 0,
        kExprI32Const, 1,
        kExprI32Sub,
        kExprLocalTee, 0,
        kExprBrIf, 0,
      kExprEnd,
    ])
    .exportAs('main');

// Mutate a custom section byte per round to get a fresh NativeModule.
builder.addCustomSection('s', [0]);
const wire_bytes = new Uint8Array(builder.toBuffer());

const kRounds = 10;
const modules = Array.from({length: kRounds}, (_, i) => {
  wire_bytes[wire_bytes.length - 1] = i;
  return new WebAssembly.Module(wire_bytes);
});

// sync[0]: main-thread round; sync[1]: worker round; sync[2]: worker ready.
const sab = new SharedArrayBuffer(12);
const sync = new Int32Array(sab);

function workerCode() {
  onmessage = ({data: {modules, sab}}) => {
    const sync = new Int32Array(sab);
    Atomics.store(sync, 2, 1);
    for (let r = 0; r < modules.length; r++) {
      while (Atomics.load(sync, 0) <= r) {
      }
      // Instantiating with a different well-known import drives
      // {UpdateWellKnownImports} into {kFoundIncompatibility} ->
      // {RemoveCompiledCodeLocked} + {AllowAnotherTopTierJobForAllFunctions},
      // and invalidates any in-flight TurboFan {PublishCodeLocked} assumptions.
      new WebAssembly.Instance(modules[r], {m: {f: Math.cos}});
      Atomics.store(sync, 1, r + 1);
    }
  };
}

const worker = new Worker(workerCode, {type: 'function'});
worker.postMessage({modules, sab});
while (Atomics.load(sync, 2) === 0) {
}

for (let r = 0; r < kRounds; r++) {
  const instance = new WebAssembly.Instance(modules[r], {m: {f: Math.sin}});
  const main = instance.exports.main;
  main(1);
  Atomics.store(sync, 0, r + 1);
  while (Atomics.load(sync, 1) <= r) {
    %WasmTriggerTierUpForTesting(main);
  }
}
worker.terminate();

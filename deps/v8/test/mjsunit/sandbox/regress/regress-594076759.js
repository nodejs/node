// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --wasm-shared --expose-gc

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const kHeapObjectTag = 1;
const kTaggedSize = 4;
const kStructField0Offset = 2 * kTaggedSize;
const kForeignAddressOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('FOREIGN_TYPE'), 'foreign_address');

const builder = new WasmModuleBuilder();
const boxType = builder.addStruct({
  fields: [makeField(wasmRefType(kWasmWaitqueueRef).shared(), true)],
  shared: true,
});

builder.addFunction('make', makeSig([], [wasmRefType(boxType)]))
    .addBody([
      kAtomicPrefix, kExprWaitqueueNew,
      kGCPrefix, kExprStructNew, boxType,
    ])
    .exportFunc();

builder.addFunction('notifyLoop', makeSig([wasmRefType(boxType), kWasmI32], []))
    .addLocals(wasmRefType(kWasmWaitqueueRef).shared(), 1)
    .addLocals(kWasmI32, 1)
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprStructGet, boxType, 0,
      kExprLocalSet, 2,
      kExprLoop, kWasmVoid,
        // Brief pause between notifies to avoid saturating the global futex
        // mutex and maximize overlap with ManagedObjectFinalizerSecondPass.
        ...wasmI32Const(200),
        kExprLocalSet, 3,
        kExprLoop, kWasmVoid,
          kExprLocalGet, 3,
          kExprI32Const, 1,
          kExprI32Sub,
          kExprLocalTee, 3,
          kExprBrIf, 0,
        kExprEnd,
        kExprLocalGet, 2,
        kExprI32Const, 0,
        kAtomicPrefix, kExprWaitqueueNotify,
        kExprDrop,
        kExprLocalGet, 1,
        kExprI32Const, 1,
        kExprI32Sub,
        kExprLocalTee, 1,
        kExprBrIf, 0,
      kExprEnd,
    ])
    .exportFunc();

const module = builder.toModule();
const instance = new WebAssembly.Instance(module);

// Shared control buffer:
//   [0]: EPT handle of the unreachable waitqueue allocated on the worker.
//   [1]: phase (0=init, 1=run notify, 2=run minor gc, 3=done).
//   [2]: count of notifier workers actively running notifyLoop.
const ctrl = new Int32Array(new SharedArrayBuffer(64));
const kHandleSlot = 0;
const kPhaseSlot = 1;
const kActiveNotifiersSlot = 2;

const kNumNotifiers = 4;

const keepBox = instance.exports.make();

const allocatorWorker = new Worker(function() {
  onmessage = function({data: msg}) {
    const {
      module,
      sab,
      kHeapObjectTag,
      kStructField0Offset,
      kForeignAddressOffset,
      kHandleSlot,
      kPhaseSlot,
    } = msg;
    const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
    const ctrl = new Int32Array(sab);
    const inst = new WebAssembly.Instance(module);

    function allocAndGetHandle() {
      const deadBox = inst.exports.make();
      const wqPtr = mem.getUint32(
          Sandbox.getAddressOf(deadBox) + kStructField0Offset, true);
      return mem.getUint32(
          wqPtr - kHeapObjectTag + kForeignAddressOffset, true);
    }

    // Allocate a shared waitqueue on this worker and immediately drop all
    // references to it, publishing only its shared EPT handle.
    const handle = allocAndGetHandle();
    Atomics.store(ctrl, kHandleSlot, handle);
    Atomics.notify(ctrl, kHandleSlot);

    // Wait until the main thread aliases the handle into `keepBox`, runs a
    // shared GC (queuing this worker's ManagedObjectFinalizer), and starts
    // notifier workers hammering `waitqueue.notify`.
    while (Atomics.load(ctrl, kPhaseSlot) < 2) {
      Atomics.wait(ctrl, kPhaseSlot, Atomics.load(ctrl, kPhaseSlot));
    }

    // Trigger this worker's pending weak global handle callbacks
    // (ManagedObjectFinalizerSecondPass) while the notifier workers are
    // concurrently accessing the aliased EPT entry.
    gc({type: 'minor'});
    Atomics.store(ctrl, kPhaseSlot, 3);
    Atomics.notify(ctrl, kPhaseSlot);
  };
}, {type: 'function'});

const notifierWorkers = [];
for (let i = 0; i < kNumNotifiers; i++) {
  const worker = new Worker(function() {
    onmessage = function({data: msg}) {
      const {module, keepBox, sab, kPhaseSlot, kActiveNotifiersSlot} = msg;
      const ctrl = new Int32Array(sab);
      const inst = new WebAssembly.Instance(module);
      const notifyLoop = inst.exports.notifyLoop;

      while (Atomics.load(ctrl, kPhaseSlot) < 1) {
        Atomics.wait(ctrl, kPhaseSlot, 0);
      }
      Atomics.add(ctrl, kActiveNotifiersSlot, 1);
      Atomics.notify(ctrl, kActiveNotifiersSlot);

      while (Atomics.load(ctrl, kPhaseSlot) < 3) {
        notifyLoop(keepBox, 10000);
      }
    };
  }, {type: 'function'});
  worker.postMessage({
    module,
    keepBox,
    sab: ctrl.buffer,
    kPhaseSlot,
    kActiveNotifiersSlot,
  });
  notifierWorkers.push(worker);
}

allocatorWorker.postMessage({
  module,
  sab: ctrl.buffer,
  kHeapObjectTag,
  kStructField0Offset,
  kForeignAddressOffset,
  kHandleSlot,
  kPhaseSlot,
});

// Wait for the worker to publish the unreachable waitqueue's EPT handle.
while (Atomics.load(ctrl, kHandleSlot) === 0) {
  Atomics.wait(ctrl, kHandleSlot, 0);
}
const aliasedHandle = Atomics.load(ctrl, kHandleSlot) >>> 0;

// Alias the unreachable waitqueue's shared EPT handle into the live `keepBox`.
const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const keepWqPtr =
    mem.getUint32(Sandbox.getAddressOf(keepBox) + kStructField0Offset, true);
mem.setUint32(
    keepWqPtr - kHeapObjectTag + kForeignAddressOffset, aliasedHandle, true);

// Run a shared GC. The worker's waitqueue Foreign dies (queuing its
// ManagedObjectFinalizer), while `keepBox` keeps the shared EPT entry marked.
gc();

// Start notifier workers hammering `waitqueue.notify` on `keepBox`.
Atomics.store(ctrl, kPhaseSlot, 1);
Atomics.notify(ctrl, kPhaseSlot);
while (Atomics.load(ctrl, kActiveNotifiersSlot) < kNumNotifiers) {
  Atomics.wait(
      ctrl, kActiveNotifiersSlot, Atomics.load(ctrl, kActiveNotifiersSlot));
}

// Trigger `ManagedObjectFinalizerSecondPass` on the allocator worker.
Atomics.store(ctrl, kPhaseSlot, 2);
Atomics.notify(ctrl, kPhaseSlot);

while (Atomics.load(ctrl, kPhaseSlot) < 3) {
  Atomics.wait(ctrl, kPhaseSlot, 2);
}

allocatorWorker.terminateAndWait();
for (const w of notifierWorkers) {
  w.terminateAndWait();
}

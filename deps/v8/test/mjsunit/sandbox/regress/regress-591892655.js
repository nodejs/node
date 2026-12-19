// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --allow-natives-syntax --expose-gc --shared-strings

function workerMain() {
  let f = function(x) {
    return x + 1;
  };
  %CompileBaseline(f);
  const trampoline =
      Sandbox.getBuiltinNames().indexOf('InterpreterEntryTrampoline');
  Sandbox.setFunctionCodeToBuiltin(f, trampoline);

  const fnSize = Sandbox.getSizeOf(f);
  const sharedTarget = %ShareObject('A'.repeat(fnSize));
  gc();

  const fnBytes = new Uint8Array(
      new Sandbox.MemoryView(Sandbox.getAddressOf(f), fnSize)).slice();
  f = null;
  postMessage('ready');

  onmessage = function() {
    // Trigger local incremental marking on the worker isolate.
    const keep = new ArrayBuffer(32 * 1024 * 1024);
    const targetView = new Uint8Array(
        new Sandbox.MemoryView(Sandbox.getAddressOf(sharedTarget), fnSize));
    targetView.set(fnBytes);
    sharedTarget(keep.byteLength);
    postMessage('done');
  };
}

const worker = new Worker(workerMain, {type: 'function'});
assertEquals('ready', worker.getMessage());

// Trigger shared incremental marking on the main isolate.
gc();
const keep = new ArrayBuffer(32 * 1024 * 1024);

worker.postMessage('run');
assertEquals('done', worker.getMessage());
worker.terminateAndWait();
gc();

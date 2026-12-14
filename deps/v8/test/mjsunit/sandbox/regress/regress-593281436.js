// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --allow-natives-syntax --expose-gc
// Suppress Deoptimizer::ZapCode on x64 so executing cleared code reaches Wasm:
// Flags: --maglev-inline-api-calls

if (!%IsConcurrentRecompilationSupported()) quit();

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
builder.exportMemoryAs('memory');
// Keep a loop in the body so only the JS-to-Wasm wrapper (which embeds
// WasmTrustedInstanceData as a HeapConstant and call_target as an immediate)
// is inlined into `caller`.
builder.addFunction('wStore', kSig_v_ii)
    .addBody([
      kExprLoop, kWasmVoid,
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kExprI32StoreMem, 2, 0,
      kExprEnd,
    ])
    .exportFunc();

const instance = builder.instantiate();
const wStore = instance.exports.wStore;
const view = new Int32Array(instance.exports.memory.buffer);
%WasmTierUpFunction(wStore);

const victim = eval('(() => 42)');
%NeverOptimizeFunction(victim);

function caller(callVictim) {
  if (callVictim) return victim();
  wStore(0, 0x41414141);
}

%PrepareFunctionForOptimization(caller);
caller(true);
caller(false);
view[0] = 0;

%DisableOptimizationFinalization();
%OptimizeFunctionOnNextCall(caller, 'concurrent');
caller(false);
%WaitForBackgroundOptimization();

// Clear all in-sandbox references to `victim`'s JSDispatchHandle while
// `caller`'s background Code object is still unfinalized.
const cell = Sandbox.dereferenceTaggedPointerField(victim, 'feedback_cell');
Sandbox.corruptObjectField(victim, 'dispatch_handle', 0);
Sandbox.corruptObjectField(cell, 'dispatch_handle', 0);

gc();

%FinalizeOptimization();
view[0] = 0;
caller(false);
assertEquals(0x41414141, view[0]);

// Once finalized (`can_have_weak_objects` is true), a subsequent GC must still
// collect the dead dispatch handle and cleanly deoptimize `caller`.
view[0] = 0;
gc();
caller(false);
assertEquals(0x41414141, view[0]);

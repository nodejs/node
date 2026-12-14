// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --allow-natives-syntax --expose-gc
// Suppress Deoptimizer::ZapCode when marking pending Code for deoptimization so
// executing a mistakenly installed Code reaches the cleared embedded object
// instead of trapping (see TODO(422951610)):
// Flags: --maglev-inline-api-calls

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const kDispatchHandleOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('JS_FUNCTION_TYPE'), 'dispatch_handle');
const kFeedbackCellOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('JS_FUNCTION_TYPE'), 'feedback_cell');
const kCellDispatchHandleOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('FEEDBACK_CELL_TYPE'), 'dispatch_handle');

// Memory64 store whose bounds check underflows if WasmTrustedInstanceData is
// replaced with `undefined` (whose memory0_size field reads as 0).
const builder = new WasmModuleBuilder();
builder.addMemory64(1, 262144);
builder.addFunction('store', kSig_v_v)
    .addBody([
      kExprI64Const, 1,
      kExprMemorySize, 0,
      kExprI64Sub,
      kExprI64Const, 44,
      kExprI64Shl,
      kExprI32Const, 42,
      kExprI32StoreMem, 0, 1,
    ])
    .exportFunc();

const instance = builder.instantiate();
const wasmStore = instance.exports.store;

function makeTarget() {
  return function target() {
    return 7;
  };
}
const target = makeTarget();
%NeverOptimizeFunction(target);
target();

// Match target's formal parameter count (0 args) so --verify-heap does not
// abort before MarkCompact runs.
function donor() {}
const donorHandle = memory.getUint32(
    (Sandbox.getAddressOf(donor) >>> 0) + kDispatchHandleOffset, true);

function caller(mode) {
  if (mode === 1) wasmStore();
  if (mode === 2) return target();
  return 1;
}

%PrepareFunctionForOptimization(caller);
for (let i = 0; i < 20; i++) {
  caller(0);
  caller(1);
  caller(2);
}

%DisableOptimizationFinalization();
%OptimizeFunctionOnNextCall(caller, 'concurrent');
// Avoid calling wasmStore() here so its entry stack check cannot finalize
// concurrent Maglev compilation before gc() runs.
caller(0);
%WaitForBackgroundOptimization();

// Compute target addresses right before overwriting (after any GC that may
// have run during compilation), and avoid JS calls so Maglev's stack-guard
// finalization interrupt does not fire before gc().
const targetAddr = Sandbox.getAddressOf(target) >>> 0;
const targetCell =
    (memory.getUint32(targetAddr + kFeedbackCellOffset, true) - 1) >>> 0;

// Drop all heap references to target's JSDispatchHandle so Major GC marks the
// pending background-built Code for deoptimization and clears its embedded
// objects (including the WasmTrustedInstanceData constant) to `undefined`.
memory.setUint32(targetAddr + kDispatchHandleOffset, donorHandle, true);
memory.setUint32(targetCell + kCellDispatchHandleOffset, donorHandle, true);
gc();

// Finalization must discard the already-deoptimized, cleared Code object
// instead of installing it onto `caller`.
%FinalizeOptimization();
assertEquals(1, caller(1));

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const memory = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const kSharedFunctionInfoOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('JS_FUNCTION_TYPE'), 'shared_function_info');
const kTrustedFunctionDataOffset = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('SHARED_FUNCTION_INFO_TYPE'),
    'trusted_function_data');

// Module A defines a struct type and an inlineable function using `ref.cast`
// (which emits `RttCanon` on the WasmTrustedInstanceData).
const builderA = new WasmModuleBuilder();
const structType = builderA.addStruct([makeField(kWasmI32, true)]);
const sig_i_r = builderA.addType(makeSig([kWasmExternRef], [kWasmI32]));
const sig_r_v = builderA.addType(makeSig([], [kWasmExternRef]));

builderA.addFunction('fnA', sig_i_r)
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      kGCPrefix, kExprRefCast, structType,
      kGCPrefix, kExprStructGet, structType, 0,
    ])
    .exportFunc();

builderA.addFunction('mkS', sig_r_v)
    .addBody([
      kGCPrefix, kExprStructNewDefault, structType,
      kGCPrefix, kExprExternConvertAny,
    ])
    .exportFunc();

const instA = builderA.instantiate();
const fnA = instA.exports.fnA;
const s = instA.exports.mkS();

// Module B re-exports an imported JS function whose WasmInternalFunction holds
// a WasmImportData (smaller than WasmTrustedInstanceData) as its implicit_arg.
const builderB = new WasmModuleBuilder();
const sigB = builderB.addType(makeSig([kWasmExternRef], [kWasmI32]));
const impIdx = builderB.addImport('m', 'f', sigB);
builderB.addExport('fnB', impIdx);
const modB = builderB.toModule();
const imp = {m: {f: (x) => 42}};

function callWasm(x) {
  return fnA(x);
}

// Optimize `callWasm` so `fnA` (including `ref.cast` / `RttCanon`) is inlined
// into JS.
%PrepareFunctionForOptimization(callWasm);
for (let i = 0; i < 10; i++) {
  callWasm(s);
}
%OptimizeFunctionOnNextCall(callWasm);
assertEquals(0, callWasm(s));

// Overwrite `sfiA.trusted_function_data` with `sfiB.trusted_function_data` and
// call `callWasm(s)` across a small number of `modB` instantiations to catch
// runtime reloads of `trusted_function_data` (either via a TrustedSpace guard
// page fault or a `ref.cast` RuntimeError).
function run() {
  let runtimeErrors = 0;
  for (let i = 0; i < 20; i++) {
    const instB = new WebAssembly.Instance(modB, imp);
    const fnB = instB.exports.fnB;
    const fnAAddr = Sandbox.getAddressOf(fnA);
    const sfiAAddr =
        memory.getUint32(fnAAddr + kSharedFunctionInfoOffset, true) - 1;
    const fnBAddr = Sandbox.getAddressOf(fnB);
    const sfiBAddr =
        memory.getUint32(fnBAddr + kSharedFunctionInfoOffset, true) - 1;
    memory.setUint32(
        sfiAAddr + kTrustedFunctionDataOffset,
        memory.getUint32(sfiBAddr + kTrustedFunctionDataOffset, true), true);
    try {
      const res = callWasm(s);
      // Optimized `callWasm` uses baked-in `instA` (returns 0); unoptimized
      // variants dispatch through overwritten `sfiA` to `imp.m.f` (returns 42).
      assertTrue(res === 0 || res === 42);
    } catch (e) {
      if (e instanceof WebAssembly.RuntimeError) {
        runtimeErrors++;
      } else {
        throw e;
      }
    }
  }
  assertEquals(0, runtimeErrors);
}
%NeverOptimizeFunction(run);
run();

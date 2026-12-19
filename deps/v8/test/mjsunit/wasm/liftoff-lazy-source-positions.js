// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-gc --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);
// Mode 0: div-by-zero, mode 1: OOB load, otherwise: unreachable.
const callee = builder.addFunction('callee', kSig_i_i).addBody([
  kExprLocalGet, 0, kExprI32Eqz,
  kExprIf, kWasmVoid,
    kExprI32Const, 1, kExprI32Const, 0, kExprI32DivS, kExprDrop,
  kExprEnd,
  kExprLocalGet, 0, kExprI32Const, 1, kExprI32Eq,
  kExprIf, kWasmVoid,
    kExprI32Const, ...wasmSignedLeb(0x20000), kExprI32LoadMem, 0, 0,
    kExprDrop,
  kExprEnd,
  kExprUnreachable,
]).exportFunc();
builder.addFunction('caller', kSig_i_i).addBody([
  kExprLocalGet, 0, kExprCallFunction, callee.index,
]).exportFunc();
const module_bytes = builder.toBuffer();

function getFrames(fn, arg) {
  Error.prepareStackTrace = (error, frames) => frames;
  try {
    fn(arg);
  } catch (e) {
    return e.stack;
  } finally {
    Error.prepareStackTrace = undefined;
  }
  assertUnreachable();
}

function checkPositions({callee, caller}) {
  const expected = [kExprI32DivS, kExprI32LoadMem, kExprUnreachable];
  for (let mode = 0; mode < 3; ++mode) {
    const pos = getFrames(callee, mode)[0].getPosition();
    assertEquals(expected[mode], module_bytes[pos]);
    // A second lookup after GC hits the cache and yields the same position.
    gc();
    assertEquals(pos, getFrames(callee, mode)[0].getPosition());
    // Multi-frame: the caller frame points at the call instruction.
    const frames = getFrames(caller, mode);
    assertEquals(pos, frames[0].getPosition());
    assertEquals(kExprCallFunction, module_bytes[frames[1].getPosition()]);
  }
}

(function TestLazySourcePositions() {
  const instance =
      new WebAssembly.Instance(new WebAssembly.Module(module_bytes));
  checkPositions(instance.exports);
  // Memory estimation accounts for the (now non-empty) cache.
  assertTrue(%EstimateCurrentMemoryConsumption() > 0);
  // Free the Liftoff code (and its cached source positions) while the module
  // stays alive, then recompile and check positions again.
  %FlushLiftoffCode();
  %WasmTriggerCodeGC();
  checkPositions(instance.exports);
})();
// Free the module to exercise removal of cached tables on code destruction.
gc();

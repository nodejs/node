// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --sandbox-testing --allow-natives-syntax --no-incremental-marking
// Flags: --maglev-inline-api-calls

const wasmBytes = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  0x01, 0x08, 0x02,
    0x60, 0x00, 0x00,
    0x60, 0x00, 0x01, 0x7e,
  0x02, 0x07, 0x01,
    0x01, 0x6d, 0x01, 0x64, 0x00, 0x00,
  0x03, 0x02, 0x01, 0x01,
  0x07, 0x09, 0x01,
    0x05, 0x72, 0x65, 0x74, 0x36, 0x34, 0x00, 0x01,
  0x0a, 0x0e, 0x01,
    0x0c, 0x00,
    0x10, 0x00,
    0x42, 0xf9, 0xac, 0xd1, 0x91, 0x81, 0x80, 0x1c,
    0x0b,
]);
let doDeoptVictim = false;
let globalCell = 1;
function deoptImport() {
  if (doDeoptVictim) {
    globalCell = 2;
  }
}
const wasmMod = new WebAssembly.Module(wasmBytes);
const wasmInst = new WebAssembly.Instance(wasmMod, { m: { d: deoptImport } });
const ret64 = wasmInst.exports.ret64;
function victim() {
  let g = globalCell;
  try {
    return ret64();
  } finally {
  }
}
%PrepareFunctionForOptimization(victim);
victim();
%OptimizeFunctionOnNextCall(victim);
const vTargets = [victim, () =>  () => 1n];
function callVictimAndCatch(idx) {
  try {
    return vTargets[idx]();
  } catch (e) {
    e.x = 42;
  }
}
%PrepareFunctionForOptimization(callVictimAndCatch);
callVictimAndCatch();
callVictimAndCatch(1);
%OptimizeFunctionOnNextCall(callVictimAndCatch);
function triggerVictim() {
  doDeoptVictim = true;
  return callVictimAndCatch(0);
}
const kHeapObjectTagMask = 0x3;
const kJSFunctionType = Sandbox.getInstanceTypeIdFor('JS_FUNCTION_TYPE');
const kFeedbackCellOffset =
    Sandbox.getFieldOffset(kJSFunctionType, 'feedback_cell');
const kFeedbackCellType = Sandbox.getInstanceTypeIdFor('FEEDBACK_CELL_TYPE');
const kFeedbackCellValueOffset =
    Sandbox.getFieldOffset(kFeedbackCellType, 'value');
const kFeedbackCellInterruptBudgetOffset = 12;
const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
const undefPtr = Sandbox.getAddressOf(undefined) + 1;
let curFc = 0;
function corruptInLoop() {
  if (curFc !== 0) {
    mem.setUint32(curFc + kFeedbackCellValueOffset, undefPtr, true);
    mem.setInt32(curFc + kFeedbackCellInterruptBudgetOffset);
  }
}
const pad = 'acc += d[0];'.repeat(20000);
const targetFn = eval(`(function maglev_osr_fn(cb1, cb2, v1, v2, d, doOsr, doDead) {
  let acc = 0.5;
  if (doOsr === 999) { ${pad} }
  for (let i = 0; i < 6; i++) {
    if (i === 0) corruptInLoop();
    if (doOsr === 1 && i === 3) %OptimizeOsr();
    if (doDead) acc += d.u;
    if (i >= 1) {
      try {
        let cb = (i & 1) ? cb1 : cb2;
        let num = cb();
        if (num > 2) {
          let vf = (i & 1) ? v1 : v2;
          vf();
        }
      } catch (err) {
      }
    }
  }
})`);
const cbA = () => 1;
const cbB = () => 2;
const cbRet = () => 3;
const noop = () => {};
const noop2 = () => {};
const throwingCb = () => { throw 123; };
(function warmup() {
  let dead = new (function Ephemeral() { this.u = 1.5; })();
  %PrepareFunctionForOptimization(targetFn);
  targetFn(throwingCb, throwingCb, noop, noop2, dead, 0);
  targetFn(cbRet, cbRet, noop, noop2, dead, 0);
  targetFn(cbA, cbB, noop, noop2, dead, 1, true);
})();
const fc0 = mem.getUint32(Sandbox.getAddressOf(targetFn) + kFeedbackCellOffset, true) & ~kHeapObjectTagMask;
const origFvTagged = mem.getUint32(fc0 + kFeedbackCellValueOffset, true);
for (let k = 0; k < 400; k++) {
  const fc = mem.getUint32(Sandbox.getAddressOf(targetFn) + kFeedbackCellOffset, true) & ~kHeapObjectTagMask;
  mem.setUint32(fc + kFeedbackCellValueOffset, origFvTagged, true);
  curFc = fc;
  targetFn(throwingCb, throwingCb, triggerVictim, triggerVictim, null, 0);
}

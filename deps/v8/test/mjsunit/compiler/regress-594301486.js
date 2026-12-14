// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const resizable_buffer = new ArrayBuffer(16, {maxByteLength: 32});
resizable_buffer.resize();
const backing_buffer = new ArrayBuffer();
let context_cell_any = 1;
context_cell_any = backing_buffer;
function nop() {}
function FakeDataView() {
  this.a0 = backing_buffer; // offset 12
  this.a1 = backing_buffer; // offset 16 (overlaps buffer_)
  this.a2 = 100;            // offset 20
  this.a3 = 100;            // offset 24
  this.a4 = 100;            // offset 28
  this.a5 = 100;            // offset 32 (overlaps raw_byte_length_)
  this.a6 = 100;            // offset 36
  this.a7 = 100;            // offset 40 (overlaps data_pointer_)
}
for (let i = 0; i < 20; i++) {
  let instance = new FakeDataView();
}
const dataViewGetter = function() {
 this.getBigUint64() >> 32n;
};
Object.defineProperty(DataView.prototype, 'boom', {get: dataViewGetter});
function probeReceiver(receiver) {
  return receiver.boom;
}
function createAndProbe(selector, branch_cond) {
  let obj = new FakeDataView();
  if (branch_cond) {
      nop();
    obj.a7 = context_cell_any;
  }
  return probeReceiver(selector === 2 ? null : obj);
}
function trigger(branch_cond, effect_branch) {
  return createAndProbe(1, effect_branch);
}
%PrepareFunctionForOptimization(dataViewGetter);
%PrepareFunctionForOptimization(probeReceiver);
%PrepareFunctionForOptimization(createAndProbe);
%PrepareFunctionForOptimization(trigger);
const data_view = new DataView(new ArrayBuffer(64));
probeReceiver(data_view);
trigger(false, true);
%OptimizeFunctionOnNextCall(trigger);
trigger();

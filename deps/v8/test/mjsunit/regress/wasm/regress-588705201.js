// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-growable-stacks --stack-size=400 --wasm-tiering-budget=100
// Flags: --cpu-profiler-sampling-interval=10

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();

const kGpRegs = 5;
const sig_f = makeSig(Array(kGpRegs + 4).fill(kWasmI64), [kWasmI64]);
const onLeaf = builder.addImport('m', 'onLeaf', kSig_i_i);
const dummy = builder.addFunction('dummy', kSig_v_v).addBody([]);

// Small non-leaf frame so the stack check runs near the segment limit and
// WasmReturnFromSegment shrinks back while incoming stack parameters hold 2
// and 4 (StackFrame::TypeToMarker(ENTRY / CONSTRUCT_ENTRY)).
const callee = builder.addFunction('callee', sig_f).addBody([
  kExprI32Const, 0,
  kExprIf, kWasmVoid,
    kExprCallFunction, dummy.index,
  kExprEnd,
  kExprLocalGet, kGpRegs,
]);

const step = builder.addFunction('step', kSig_i_i);
step.addBody([
  kExprLocalGet, 0,
  kExprIf, kWasmI32,
    kExprLocalGet, 0,
    kExprI32Const, 1,
    kExprI32Sub,
    kExprCallFunction, step.index,
  kExprElse,
    kExprI32Const, ...wasmSignedLeb(500),
    kExprLocalSet, 0,
    kExprLoop, kWasmVoid,
      ...Array(kGpRegs).fill([kExprI64Const, 0]).flat(),
      kExprI64Const, 2,
      kExprI64Const, 4,
      kExprI64Const, 2,
      kExprI64Const, 4,
      kExprCallFunction, callee.index,
      kExprDrop,
      kExprLocalGet, 0,
      kExprI32Const, 1,
      kExprI32Sub,
      kExprLocalTee, 0,
      kExprBrIf, 0,
    kExprEnd,
    kExprI32Const, 41,
    kExprCallFunction, onLeaf,
  kExprEnd,
]).exportFunc();

let leafCalls = 0;
const instance = builder.instantiate({
  m: {
    onLeaf(v) {
      ++leafCalls;
      return v + 1;
    },
  },
});
const run = WebAssembly.promising(instance.exports.step);

d8.profiler.setOnProfileEndListener(() => {});
console.profile();
const promises = [];
for (let depth = 50; depth <= 110; ++depth) {
  promises.push(run(depth));
}
assertPromiseResult(Promise.all(promises), results => {
  console.profileEnd();
  assertEquals(promises.length, leafCalls);
  for (const r of results) {
    assertEquals(42, r);
  }
});

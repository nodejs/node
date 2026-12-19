// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --trace-turbo-graph --no-liftoff --no-wasm-lazy-compilation
// Flags: --wasm-bulkmem-inlining

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.addMemory(1, 1);

// The two 16-byte stores cover bytes 0..15 and 1..16.
// CHECK-LABEL: Begin compiling method fill17 using Turboshaft
// CHECK-LABEL: ----- Graph generation -----
// CHECK-NOT: Store *(
// CHECK: [[FILL:[0-9]+]]: Simd128Splat({{.*}})[I8x16]
// CHECK-NEXT: Store *(#[[BASE:[0-9]+]]) = #[[FILL]] [raw, Simd128,
// CHECK-NEXT: Store *(#[[BASE]] + 1) = #[[FILL]] [raw, Simd128,
// CHECK-NOT: Store *(
// CHECK: Return(
// CHECK-LABEL: ----- V8.
builder.addFunction('fill17', kSig_v_ii).addBody([
  kExprLocalGet, 0, kExprLocalGet, 1, ...wasmI32Const(17),
  kNumericPrefix, kExprMemoryFill, 0,
]);
builder.toModule();

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-deopt --allow-natives-syntax
// Flags: --wasm-inlining --liftoff --no-jit-fuzzing

d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

(function TestMayDeoptGatingSkipsParentFrameState() {
  // Verify InliningTree::ComputeMayDeopt() skips creating a parent FrameState
  // when inlining a non-deopting direct callee: `main` has 500 locals LIVE
  // across the inlined direct call `helper`, then uses them and executes a
  // `call_ref` where all 500 locals are dead. Without `may_deopt()` gating,
  // `InlineWasmCall(helper)` would exceed `max_deopt_input_count` (500) and
  // call `disable_deopts()`, preventing the subsequent `call_ref` from
  // deoptimizing.
  let builder = new WasmModuleBuilder();
  let funcRefT = builder.addType(kSig_i_i);

  builder.addFunction("inc", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Add])
    .exportFunc();
  builder.addFunction("dec", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Sub])
    .exportFunc();

  let leaf = builder.addFunction("leaf", kSig_i_i)
    .addBody([kExprLocalGet, 0, kExprI32Const, 5, kExprI32Add]);
  // Call `leaf` so `helper` has non-empty feedback (`Mode::kVector`) rather
  // than staying `Mode::kUninitialized`, exercising `ComputeMayDeopt()`'s
  // per-call-site loop on a non-deopting call.
  let helper = builder.addFunction("helper", kSig_i_i)
    .addBody([kExprLocalGet, 0, kExprCallFunction, leaf.index]);

  const kLocalCount = 500;
  let body = [];
  for (let i = 0; i < kLocalCount; ++i) {
    body.push(kExprI32Const, 1, kExprLocalSet, ...wasmUnsignedLeb(2 + i));
  }
  // Direct call to non-deopting `helper` with all 500 locals live!
  body.push(kExprLocalGet, 0, kExprCallFunction, helper.index);
  for (let i = 0; i < kLocalCount; ++i) {
    body.push(kExprLocalGet, ...wasmUnsignedLeb(2 + i), kExprI32Add);
  }
  // Now all 500 locals are dead across `call_ref` -> must still deopt!
  body.push(kExprLocalGet, 1, kExprCallRef, funcRefT);

  let mainSig = makeSig([kWasmI32, wasmRefType(funcRefT)], [kWasmI32]);
  builder.addFunction("main", mainSig)
    .addLocals(kWasmI32, kLocalCount)
    .addBody(body).exportFunc();

  let wasm = builder.instantiate().exports;
  // helper(10) + 500 = 515; inc(515) = 516.
  assertEquals(516, wasm.main(10, wasm.inc));
  %WasmTierUpFunction(wasm.main);
  assertEquals(516, wasm.main(10, wasm.inc));
  if (%IsWasmTieringPredictable()) {
    assertTrue(%IsTurboFanFunction(wasm.main));
  }
  assertEquals(514, wasm.main(10, wasm.dec));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
})();

(function TestDeoptNestedUnderNonDeoptingPolymorphicCallSite() {
  // Soundness test: `main` (with a live local `x` across the call) calls
  // `wrapper`, whose `call_ref` has both an imported JS target
  // (`has_non_inlineable_targets == true`, so `wrapper`'s own `call_ref`
  // cannot deopt) and an inlined Wasm callee `inner` that DOES emit a
  // speculative deopt. `ComputeMayDeopt()` must still recurse into `inner`
  // and propagate `may_deopt() == true` up through `wrapper` to `main` so
  // `main`'s parent FrameState preserves `x` across the nested deopt.
  let builder = new WasmModuleBuilder();
  let leafSig = builder.addType(kSig_i_i);
  let wrapSig = builder.addType(
      makeSig([kWasmI32, wasmRefType(leafSig)], [kWasmI32]));
  let jsAdd = builder.addImport("env", "jsAdd", wrapSig);
  builder.addExport("jsAdd", jsAdd);

  builder.addFunction("inc", leafSig)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Add])
    .exportFunc();
  builder.addFunction("dec", leafSig)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Sub])
    .exportFunc();

  let inner = builder.addFunction("inner", wrapSig)
    .addBody([
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprCallRef, leafSig,
    ]).exportFunc();

  let mainSig = makeSig(
      [kWasmI32, wasmRefType(wrapSig), wasmRefType(leafSig)], [kWasmI32]);
  let wrapper = builder.addFunction("wrapper", mainSig)
    .addBody([
      kExprLocalGet, 0,
      kExprLocalGet, 2,
      kExprLocalGet, 1,
      kExprCallRef, wrapSig,
    ]);

  builder.addFunction("main", mainSig)
    .addLocals(kWasmI32, 1)
    .addBody([
      kExprLocalGet, 0, kExprI32Const, 10, kExprI32Mul, kExprLocalSet, 3,
      kExprLocalGet, 0, kExprLocalGet, 1, kExprLocalGet, 2,
      kExprCallFunction, wrapper.index,
      kExprLocalGet, 3, kExprI32Add,
    ]).exportFunc();

  let wasm = builder.instantiate({
    env: {jsAdd: (x) => x + 100},
  }).exports;
  // Warm up `wrapper`'s call_ref with both imported `jsAdd` and Wasm `inner`.
  assertEquals(100 + 5 + 50, wasm.main(5, wasm.jsAdd, wasm.inc));
  assertEquals(6 + 50, wasm.main(5, wasm.inner, wasm.inc));
  %WasmTierUpFunction(wasm.main);
  assertEquals(100 + 5 + 50, wasm.main(5, wasm.jsAdd, wasm.inc));
  assertEquals(6 + 50, wasm.main(5, wasm.inner, wasm.inc));
  if (%IsWasmTieringPredictable()) {
    assertTrue(%IsTurboFanFunction(wasm.main));
  }
  // Trigger deopt inside `inner` (new target `dec`), unwinding through
  // `wrapper` and `main`.
  assertEquals(4 + 50, wasm.main(5, wasm.inner, wasm.dec));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
})();

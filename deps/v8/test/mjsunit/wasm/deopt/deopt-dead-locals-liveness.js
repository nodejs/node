// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-deopt --allow-natives-syntax --expose-gc
// Flags: --wasm-inlining --liftoff --no-jit-fuzzing
// Flags: --wasm-inlining-ignore-call-counts

d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

// Adversarial tests for local liveness at deopt points: in all of these the
// local {kX} is *live* at the deopt point (the call_ref), but only via a
// control-flow edge that a sloppy liveness analysis might miss (exceptional
// edges out of the middle of a try/try_table block, branches skipping a later
// {local.set}, loop backedges). If the local is wrongly considered dead, the
// deoptimized frame contains `Smi::zero()` instead of the struct.

function addCallees(builder) {
  let funcRefT = builder.addType(kSig_i_ii);
  let gc = builder.addImport("m", "gc", kSig_v_v);
  let tag = builder.addTag(kSig_v_v);
  builder.addFunction("add", funcRefT)
    .addBody([kExprLocalGet, 0, kExprLocalGet, 1, kExprI32Add])
    .exportFunc();
  builder.addFunction("mul", funcRefT)
    .addBody([
      kExprCallFunction, gc,
      kExprLocalGet, 0, kExprLocalGet, 1, kExprI32Mul])
    .exportFunc();
  builder.addFunction("thrower", funcRefT)
    .addBody([kExprCallFunction, gc, kExprThrow, tag])
    .exportFunc();
  return {funcRefT, tag};
}

function testDeopt(wasm, args, expectedAdd, deoptTarget, expectedDeopt) {
  let fct = wasm.main;
  assertEquals(expectedAdd, fct(...args, wasm.add));
  %WasmTierUpFunction(fct);
  assertEquals(expectedAdd, fct(...args, wasm.add));
  if (%IsWasmTieringPredictable()) assertTrue(%IsTurboFanFunction(fct));
  assertEquals(expectedDeopt, fct(...args, wasm[deoptTarget]));
  if (%IsWasmTieringPredictable()) assertFalse(%IsTurboFanFunction(fct));
  assertEquals(expectedAdd, fct(...args, wasm.add));
  assertEquals(expectedDeopt, fct(...args, wasm[deoptTarget]));
}

const kA = 0, kTarget = 1, kX = 2, kR = 3, kI = 4;

// {makeBody} gets the type indices and returns the body of
// main(a: i32, target: funcref) with locals x: (ref null struct), r: i32,
// i: i32.
function runTest(name, makeBody, expectedAdd, deoptTarget, expectedDeopt,
                 makeInner) {
  print(name);
  let builder = new WasmModuleBuilder();
  let types = addCallees(builder);
  types.struct = builder.addStruct([makeField(kWasmI32, true)]);
  let sig = makeSig([kWasmI32, wasmRefType(types.funcRefT)], [kWasmI32]);
  if (makeInner) {
    types.inner = builder.addFunction("inner", sig).addBody(makeInner(types));
  }
  builder.addFunction("main", sig)
    .addLocals(wasmRefNullType(types.struct), 1).addLocals(kWasmI32, 2)
    .addBody(makeBody(types)).exportFunc();
  let wasm = builder.instantiate({m: {gc}}).exports;
  testDeopt(wasm, [10], expectedAdd, deoptTarget, expectedDeopt);
}

// x = new struct(<value on stack>).
let setX = ({struct}) => [kGCPrefix, kExprStructNew, struct, kExprLocalSet, kX];
let setXConst = (types, value) => [...wasmI32Const(value), ...setX(types)];
let getXField = ({struct}) =>
    [kExprLocalGet, kX, kGCPrefix, kExprStructGet, struct, 0];
// r = target(<value on stack>, operand).
let callTarget = ({funcRefT}, operand) => [
  ...wasmI32Const(operand), kExprLocalGet, kTarget, kExprCallRef, funcRefT];

runTest("LegacyTryKillAfterCall", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprTry, kWasmVoid,
    kExprLocalGet, kA, ...callTarget(types, 3), kExprLocalSet, kR,
    ...setXConst(types, 77),
  kExprCatch, types.tag,
  kExprEnd,
  kExprLocalGet, kR, ...getXField(types), kExprI32Add,
], 13 + 77, "thrower", 0 + 10);

runTest("LegacyTryCatchAllKillAfterCall", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprTry, kWasmVoid,
    kExprLocalGet, kA, ...callTarget(types, 3), kExprLocalSet, kR,
    ...setXConst(types, 77),
  kExprCatchAll,
    // Kill in the handler after reading.
    ...getXField(types), kExprLocalSet, kR,
    ...setXConst(types, 5),
  kExprEnd,
  kExprLocalGet, kR, ...getXField(types), kExprI32Add,
], 13 + 77, "thrower", 10 + 5);

runTest("DelegateKillAfterCall", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprTry, kWasmVoid,
    kExprTry, kWasmVoid,
      kExprLocalGet, kA, ...callTarget(types, 3), kExprLocalSet, kR,
      ...setXConst(types, 77),
    kExprDelegate, 0,
    // Another kill between the inner try and the handler.
    ...setXConst(types, 77),
  kExprCatch, types.tag,
  kExprEnd,
  kExprLocalGet, kR, ...getXField(types), kExprI32Add,
], 13 + 77, "thrower", 0 + 10);

runTest("NestedTryKillInOuterTry", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprTry, kWasmVoid,
    kExprTry, kWasmVoid,
      kExprLocalGet, kA, ...callTarget(types, 3), kExprLocalSet, kR,
    kExprCatchAll,
      // Rethrow to the outer handler which reads x.
      kExprRethrow, 0,
    kExprEnd,
    ...setXConst(types, 77),
  kExprCatchAll,
  kExprEnd,
  kExprLocalGet, kR, ...getXField(types), kExprI32Add,
], 13 + 77, "thrower", 0 + 10);

runTest("InlinedCalleeThrowsKillAfterCall", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprTry, kWasmVoid,
    kExprLocalGet, kA, kExprLocalGet, kTarget,
    kExprCallFunction, types.inner.index, kExprLocalSet, kR,
    ...setXConst(types, 77),
  kExprCatch, types.tag,
  kExprEnd,
  kExprLocalGet, kR, ...getXField(types), kExprI32Add,
], 13 + 77, "thrower", 0 + 10,
(types) => [kExprLocalGet, 0, ...wasmI32Const(3), kExprLocalGet, 1,
            kExprCallRef, types.funcRefT]);

runTest("ConditionalKillInLoop", (types) => [
  kExprLocalGet, kA, ...setX(types),
  ...wasmI32Const(2), kExprLocalSet, kI,
  kExprLoop, kWasmVoid,
    kExprLocalGet, kR, ...getXField(types), kExprI32Add,
    ...callTarget(types, 1), kExprLocalSet, kR,
    kExprLocalGet, kA, kExprI32Eqz,
    kExprIf, kWasmVoid, ...setXConst(types, 77), kExprEnd,
    kExprLocalGet, kI, kExprI32Const, 1, kExprI32Sub, kExprLocalTee, kI,
    kExprBrIf, 0,
  kExprEnd,
  kExprLocalGet, kR,
], 22, "mul", 20);

runTest("BrIfSkipsKill", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprBlock, kWasmVoid,
    kExprLocalGet, kA, ...callTarget(types, 3), kExprLocalSet, kR,
    kExprLocalGet, kA, kExprBrIf, 0,
    ...setXConst(types, 77),
  kExprEnd,
  kExprLocalGet, kR, ...getXField(types), kExprI32Add,
], 13 + 10, "mul", 30 + 10);

runTest("TeeKillInOneBranch", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprLocalGet, kA, ...callTarget(types, 3), kExprLocalSet, kR,
  kExprLocalGet, kA, kExprI32Eqz,
  kExprIf, kWasmI32,
    ...wasmI32Const(77), kGCPrefix, kExprStructNew, types.struct,
    kExprLocalTee, kX, kGCPrefix, kExprStructGet, types.struct, 0,
  kExprElse,
    ...getXField(types),
  kExprEnd,
  kExprLocalGet, kR, kExprI32Add,
], 13 + 10, "mul", 30 + 10);

runTest("BrTableOneTargetReads", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprBlock, kWasmVoid,
    kExprBlock, kWasmVoid,
      kExprLocalGet, kA, ...callTarget(types, 3), kExprLocalSet, kR,
      kExprLocalGet, kA, kExprI32Const, 1, kExprI32And,
      kExprBrTable, 1, 0, 1,
    kExprEnd,
    kExprLocalGet, kR, ...getXField(types), kExprI32Add, kExprLocalSet, kR,
  kExprEnd,
  ...setXConst(types, 77),
  kExprLocalGet, kR, ...getXField(types), kExprI32Add,
], 13 + 10 + 77, "mul", 30 + 10 + 77);

runTest("OuterLoopBackEdgeReads", (types) => [
  kExprLocalGet, kA, ...setX(types),
  ...wasmI32Const(2), kExprLocalSet, kI,
  kExprLoop, kWasmVoid,
    kExprLocalGet, kR, ...getXField(types), kExprI32Add, kExprLocalSet, kR,
    kExprLocalGet, kA, kExprLocalGet, kI, kExprI32Add, ...setX(types),
    kExprLoop, kWasmVoid,
      kExprLocalGet, kR, ...callTarget(types, 1), kExprLocalSet, kR,
      kExprI32Const, 0, kExprBrIf, 0,
    kExprEnd,
    kExprLocalGet, kI, kExprI32Const, 1, kExprI32Sub, kExprLocalTee, kI,
    kExprBrIf, 0,
  kExprEnd,
  kExprLocalGet, kR,
], 24, "mul", 22);

runTest("BrOnNullSkipsKill", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprBlock, kWasmVoid,
    kExprLocalGet, kA, ...callTarget(types, 3), kExprLocalSet, kR,
    kExprRefNull, types.struct, kExprBrOnNull, 0,
    kExprDrop,
    ...setXConst(types, 77),
  kExprEnd,
  kExprLocalGet, kR, ...getXField(types), kExprI32Add,
], 13 + 10, "mul", 30 + 10);

// try_table cannot be mixed with legacy exception handling in one module.
runTest("TryTableKillAfterCall", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprBlock, kWasmVoid,
    kExprTryTable, kWasmVoid, 1, kCatchNoRef, types.tag, 0,
      kExprLocalGet, kA, ...callTarget(types, 3), kExprLocalSet, kR,
      ...setXConst(types, 77),
    kExprEnd,
  kExprEnd,
  kExprLocalGet, kR, ...getXField(types), kExprI32Add,
], 13 + 77, "thrower", 0 + 10);

runTest("TryTableInlinedCalleeThrowsKillAfterCall", (types) => [
  kExprLocalGet, kA, ...setX(types),
  kExprBlock, kWasmVoid,
    kExprTryTable, kWasmVoid, 1, kCatchNoRef, types.tag, 0,
      kExprLocalGet, kA, kExprLocalGet, kTarget,
      kExprCallFunction, types.inner.index, kExprLocalSet, kR,
      ...setXConst(types, 77),
    kExprEnd,
  kExprEnd,
  kExprLocalGet, kR, ...getXField(types), kExprI32Add,
], 13 + 77, "thrower", 0 + 10,
(types) => [kExprLocalGet, 0, ...wasmI32Const(3), kExprLocalGet, 1,
            kExprCallRef, types.funcRefT]);

runTest("TryTableCatchToLoopHeader", (types) => [
  kExprLocalGet, kA, ...setX(types),
  // The catch target is the loop header, i.e. the exception edge is a
  // backward edge to code that reads x.
  kExprLoop, kWasmVoid,
    kExprLocalGet, kI, ...getXField(types), kExprI32Add, kExprLocalSet, kI,
    kExprLocalGet, kI, ...wasmI32Const(25), kExprI32LtS,
    kExprIf, kWasmVoid,
      kExprTryTable, kWasmVoid, 1, kCatchAllNoRef, 1,
        kExprLocalGet, kA, ...callTarget(types, 3), kExprLocalSet, kR,
      kExprEnd,
    kExprEnd,
  kExprEnd,
  ...setXConst(types, 77),
  kExprLocalGet, kR, kExprLocalGet, kI, kExprI32Add,
  ...getXField(types), kExprI32Add,
], 13 + 10 + 77, "thrower", 0 + 30 + 77);

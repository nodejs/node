// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-deopt --allow-natives-syntax --expose-gc
// Flags: --wasm-inlining --liftoff --no-jit-fuzzing

d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

// Exercises deoptimization when a function has dead locals of every non-SIMD
// type (i32, i64, f32, f64, externref, structref, non-nullable ref, i31ref),
// including dead locals overwritten before reuse, across if/else, loops,
// try_table handlers, call_indirect, and inlined frames, plus GC running after
// deoptimization into Liftoff while dead ref locals hold `Smi::zero()`.

(function TestDeadLocalsAllTypesAndGcAfterDeopt() {
  let builder = new WasmModuleBuilder();
  let structT = builder.addStruct([makeField(kWasmI32, true)]);
  let funcRefT = builder.addType(kSig_i_ii);
  let triggerGcImport = builder.addImport("env", "triggerGc", kSig_v_v);

  builder.addFunction("add", funcRefT)
    .addBody([kExprLocalGet, 0, kExprLocalGet, 1, kExprI32Add])
    .exportFunc();
  builder.addFunction("mul", funcRefT)
    .addBody([kExprLocalGet, 0, kExprLocalGet, 1, kExprI32Mul])
    .exportFunc();

  // Params: (0: i32 dead_param, 1: i64 dead_i64_param, 2: externref dead_ref,
  //          3: i32 live_a, 4: i32 live_b, 5: i64 live_i64_param,
  //          6: (ref $funcRefT) callee)
  // Locals:
  //   7: i32 (dead: set after last struct.new -> register-resident)
  //   8: i64 (dead: overwritten with local.set after call_ref before read)
  //   9: i64 (dead: constant in Liftoff, never read after call_ref)
  //  10: i64 (live: read after call_ref, exercises 32-bit int64 lowering after
  //           dead i64 locals)
  //  11: f32 (dead: overwritten with local.tee after call_ref before read;
  //           register-resident at call_ref)
  //  12: f64 (live: read after call_ref)
  //  13: externref (dead: set after last struct.new -> register-resident; holds
  //                 Smi::zero() after deopt when triggerGc runs!)
  //  14: (ref null $structT) (dead: spilled to stack by struct.new)
  //  15: (ref $structT) (non-nullable dead local; spilled by struct.new)
  //  16: i31ref (dead: set after last struct.new -> register-resident)
  //  17: (ref null $structT) (live: read after call_ref)
  //  18: i32 (dead: constant in Liftoff, never read after call_ref)
  //  19: f64 (dead: set after last struct.new -> register-resident)
  let mainSig = makeSig(
      [kWasmI32, kWasmI64, kWasmExternRef, kWasmI32, kWasmI32, kWasmI64,
       wasmRefType(funcRefT)],
      [kWasmI32]);

  builder.addFunction("main", mainSig)
    .addLocals(kWasmI32, 1)                // 7
    .addLocals(kWasmI64, 3)                // 8, 9, 10
    .addLocals(kWasmF32, 1)                // 11
    .addLocals(kWasmF64, 1)                // 12
    .addLocals(kWasmExternRef, 1)          // 13
    .addLocals(wasmRefNullType(structT), 1)// 14
    .addLocals(wasmRefType(structT), 1)    // 15
    .addLocals(kWasmI31Ref, 1)             // 16
    .addLocals(wasmRefNullType(structT), 1)// 17
    .addLocals(kWasmI32, 1)                // 18
    .addLocals(kWasmF64, 1)                // 19
    .addBody([
      // Populate stack-spilled locals first (struct.new spills all registers).
      ...wasmI32Const(99), kGCPrefix, kExprStructNew, structT,
      kExprLocalSet, 14,
      ...wasmI32Const(88), kGCPrefix, kExprStructNew, structT,
      kExprLocalSet, 15,
      kExprI32Const, 5, kGCPrefix, kExprStructNew, structT, kExprLocalSet, 17,

      // Populate register-resident dead and live locals after the last
      // struct.new so Liftoff keeps them in kRegister at the call_ref deopt
      // point.
      kExprLocalGet, 0, kExprI32Const, 1, kExprI32Add, kExprLocalSet, 7,
      kExprLocalGet, 1, ...wasmI64Const(7n), kExprI64Add, kExprLocalSet, 8,
      ...wasmI64Const(42n), kExprLocalSet, 9,
      kExprLocalGet, 5, ...wasmI64Const(1000n), kExprI64Add, kExprLocalSet, 10,
      kExprLocalGet, 0, kExprF32SConvertI32, kExprLocalSet, 11,
      ...wasmF64Const(10.0), kExprLocalSet, 12,
      kExprLocalGet, 0, kExprF64SConvertI32, kExprLocalSet, 19,
      kExprLocalGet, 2, kExprLocalSet, 13,
      ...wasmI32Const(77), kGCPrefix, kExprRefI31, kExprLocalSet, 16,
      kExprI32Const, 42, kExprLocalSet, 18,

      // Deopt point!
      kExprLocalGet, 3,
      kExprLocalGet, 4,
      kExprLocalGet, 6,
      kExprCallRef, funcRefT,

      // Trigger GC inside deoptimized Liftoff frame while dead ref locals
      // (2, 13, 14, 15, 16) hold `Smi::zero()`.
      kExprCallFunction, triggerGcImport,

      // Overwrite dead locals 8 & 11 before reading them.
      ...wasmI64Const(3n), kExprLocalSet, 8,
      kExprLocalGet, 8, kExprI32ConvertI64, kExprI32Add,
      ...wasmF32Const(2.0), kExprLocalTee, 11,
      ...wasmF32Const(2.0), kExprF32Eq, kExprI32Add,
      // Read live locals 5, 10, 12 & 17 (including upper 32 bits of i64 locals
      // to verify 32-bit Int64Lowering high words!).
      kExprLocalGet, 5, kExprI32ConvertI64, kExprI32Add,
      kExprLocalGet, 5, ...wasmI64Const(32n), kExprI64ShrU, kExprI32ConvertI64,
      kExprI32Add,
      kExprLocalGet, 10, kExprI32ConvertI64, kExprI32Add,
      kExprLocalGet, 10, ...wasmI64Const(32n), kExprI64ShrU, kExprI32ConvertI64,
      kExprI32Add,
      kExprLocalGet, 12, ...wasmF64Const(10.0), kExprF64Eq, kExprI32Add,
      kExprLocalGet, 17, kGCPrefix, kExprStructGet, structT, 0, kExprI32Add,
    ]).exportFunc();

  let doGc = false;
  let wasm = builder.instantiate({
    env: {
      triggerGc() {
        if (doGc) gc();
      }
    }
  }).exports;

  // param 5 = (0x12n << 32n) + 6n -> low=6, high=18; local 10 = param 5 + 1000
  // -> low=1006, high=18.
  // Expected: callee(3, 4) + 3 + 1 + 6 + 18 + 1006 + 18 + 1 + 5
  //         = callee + 1058.
  const kLiveI64 = (18n << 32n) + 6n;
  assertEquals(7 + 1058, wasm.main(11, 22n, {a: 1}, 3, 4, kLiveI64, wasm.add));
  %WasmTierUpFunction(wasm.main);
  assertEquals(7 + 1058, wasm.main(11, 22n, {a: 2}, 3, 4, kLiveI64, wasm.add));
  if (%IsWasmTieringPredictable()) {
    assertTrue(%IsTurboFanFunction(wasm.main));
  }
  doGc = true;
  // Trigger deopt + GC in materialized Liftoff frame.
  assertEquals(12 + 1058, wasm.main(11, 22n, {a: 3}, 3, 4, kLiveI64, wasm.mul));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
})();

(function TestAliasedLiveAndDeadRegisters() {
  // Regression test for Liftoff register aliasing: `local.get $live; local.set
  // $dead` ($dead > $live) causes Liftoff to share a single physical register
  // between the live local and the higher-indexed dead local. Deoptimizing
  // must NOT overwrite that shared register with `Smi::zero()`!
  let builder = new WasmModuleBuilder();
  let structT = builder.addStruct([makeField(kWasmI32, true)]);
  let funcRefT = builder.addType(kSig_i_i);

  builder.addFunction("inc", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Add])
    .exportFunc();
  builder.addFunction("dec", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Sub])
    .exportFunc();

  // Params: (0: i32 x, 1: (ref $funcRefT) callee)
  // Locals:
  //   2: (ref null $structT) live_ref | 3: (ref null $structT) dead (aliases 2)
  //   4: i32 live_i32                 | 5: i32 dead_i32 (aliases 4)
  //   6: i64 live_i64                 | 7: i64 dead_i64 (aliases 6)
  //   8: f64 live_f64                 | 9: f64 dead_f64 (aliases 8)
  let mainSig = makeSig([kWasmI32, wasmRefType(funcRefT)], [kWasmI32]);
  builder.addFunction("main", mainSig)
    .addLocals(wasmRefNullType(structT), 2)  // 2 (live), 3 (dead)
    .addLocals(kWasmI32, 2)                  // 4 (live), 5 (dead)
    .addLocals(kWasmI64, 2)                  // 6 (live), 7 (dead)
    .addLocals(kWasmF64, 2)                  // 8 (live), 9 (dead)
    .addBody([
      // Allocate struct first (spills regs), then reload/compute live locals
      // into registers and alias each with a higher-indexed dead local.
      ...wasmI32Const(1234), kGCPrefix, kExprStructNew, structT,
      kExprLocalSet, 2,
      kExprLocalGet, 2, kExprLocalSet, 3,  // dead ref aliases live ref reg!
      kExprLocalGet, 0, kExprI32Const, 7, kExprI32Add, kExprLocalSet, 4,
      kExprLocalGet, 4, kExprLocalSet, 5,  // dead i32 aliases live i32 reg!
      kExprLocalGet, 0, kExprI64SConvertI32,
      ...wasmI64Const((29n << 32n) + 100n), kExprI64Add,
      kExprLocalSet, 6,
      kExprLocalGet, 6, kExprLocalSet, 7,  // dead i64 aliases live reg/pair!
      kExprLocalGet, 0, kExprF64SConvertI32, kExprLocalSet, 8,
      kExprLocalGet, 8, kExprLocalSet, 9,  // dead f64 aliases live f64 reg!

      // Deopt point while live and dead locals share physical registers!
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprCallRef, funcRefT,

      // Dereference live struct ref and read all live scalars (both 32-bit
      // halves of live i64 local 6)!
      kExprLocalGet, 2, kGCPrefix, kExprStructGet, structT, 0, kExprI32Add,
      kExprLocalGet, 4, kExprI32Add,
      kExprLocalGet, 6, kExprI32ConvertI64, kExprI32Add,
      kExprLocalGet, 6, ...wasmI64Const(32n), kExprI64ShrU, kExprI32ConvertI64,
      kExprI32Add,
      kExprLocalGet, 8, ...wasmF64Const(10.0), kExprF64Eq, kExprI32Add,
    ]).exportFunc();

  let wasm = builder.instantiate().exports;
  // x=10: callee(10) + 1234 + 17 + 110 + 29 + 1 = callee(10) + 1391.
  assertEquals(11 + 1391, wasm.main(10, wasm.inc));
  %WasmTierUpFunction(wasm.main);
  assertEquals(11 + 1391, wasm.main(10, wasm.inc));
  if (%IsWasmTieringPredictable()) {
    assertTrue(%IsTurboFanFunction(wasm.main));
  }
  assertEquals(9 + 1391, wasm.main(10, wasm.dec));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
})();

(function TestLiveLocalsPreservedAcrossTryTableCatchAndLoops() {
  let builder = new WasmModuleBuilder();
  let tag = builder.addTag(kSig_v_v);
  let funcRefT = builder.addType(kSig_i_i);

  builder.addFunction("ok", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Add])
    .exportFunc();
  builder.addFunction("ok2", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 2, kExprI32Add])
    .exportFunc();
  builder.addFunction("throwing", funcRefT)
    .addBody([kExprThrow, tag])
    .exportFunc();

  // Loop with try_table:
  // - param 0 (n): loop counter
  // - param 1 (catch_val): ONLY read inside the outer catch target block!
  // - param 2 (backedge_only): ONLY read at the top of the loop *before*
  //   call_ref, so its liveness at call_ref depends purely on the loop
  //   backedge!
  // - param 3 (callee): function ref
  // - local 4 (acc): read across loop backedge AND after loop
  // - local 5 (dead_temp): written before call_ref and never read after
  let mainSig = makeSig(
      [kWasmI32, kWasmI32, kWasmI32, wasmRefType(funcRefT)], [kWasmI32]);
  builder.addFunction("main", mainSig)
    .addLocals(kWasmI32, 2)  // 4: acc, 5: dead_temp
    .addBody([
      kExprBlock, kWasmVoid,  // catch target (depth 1 from try_table)
        kExprLoop, kWasmVoid,
          // Read param 2 only before call_ref (live at call_ref via backedge).
          kExprLocalGet, 4,
          kExprLocalGet, 2,
          kExprI32Add,
          kExprLocalSet, 4,
          kExprLocalGet, 0,
          ...wasmI32Const(100),
          kExprI32Add,
          kExprLocalSet, 5,  // dead_temp (never read after call_ref)
          kExprTryTable, kWasmVoid, 1, kCatchNoRef, tag, 1,  // -> outer block
            kExprLocalGet, 0,
            kExprLocalGet, 3,
            kExprCallRef, funcRefT,
            kExprLocalGet, 4,
            kExprI32Add,
            kExprLocalSet, 4,
          kExprEnd,
          kExprLocalGet, 0,
          kExprI32Const, 1,
          kExprI32Sub,
          kExprLocalTee, 0,
          kExprBrIf, 0,  // loop backedge
        kExprEnd,
        kExprLocalGet, 4,
        kExprReturn,
      kExprEnd,  // caught!
      kExprLocalGet, 1,  // catch_val (param 1)
      kExprLocalGet, 4,  // acc
      kExprI32Add,
    ]).exportFunc();

  let wasm = builder.instantiate().exports;
  // ok: 3 * backedge_only(10) + ok(3)+ok(2)+ok(1) = 30 + 9 = 39.
  assertEquals(39, wasm.main(3, 42, 10, wasm.ok));
  %WasmTierUpFunction(wasm.main);
  assertEquals(39, wasm.main(3, 42, 10, wasm.ok));
  if (%IsWasmTieringPredictable()) {
    assertTrue(%IsTurboFanFunction(wasm.main));
  }
  // Deopt onto `ok2` on iteration 1, then execute 2 more iterations across the
  // loop backedge verifying `backedge_only` (param 2) stayed live!
  // 3 * 10 + ok2(3)+ok2(2)+ok2(1) = 30 + (5+4+3) = 42.
  assertEquals(42, wasm.main(3, 42, 10, wasm.ok2));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
  // Re-tier up and deopt onto `throwing` -> caught -> catch_val(42) + acc(10).
  %WasmTierUpFunction(wasm.main);
  assertEquals(39, wasm.main(3, 42, 10, wasm.ok));
  assertEquals(52, wasm.main(3, 42, 10, wasm.throwing));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
})();

(function TestInlinedCallerDeadLocalsAnd500DeadLocals() {
  // With 500 dead locals in the caller, dead-local pruning keeps the
  // FrameState well below max_deopt_input_count (500) so deopt still works!
  let builder = new WasmModuleBuilder();
  let funcRefT = builder.addType(kSig_i_i);

  builder.addFunction("inc", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Add])
    .exportFunc();
  builder.addFunction("dec", funcRefT)
    .addBody([kExprLocalGet, 0, kExprI32Const, 1, kExprI32Sub])
    .exportFunc();

  let callee = builder.addFunction(
      "callee", makeSig([kWasmI32, wasmRefType(funcRefT)], [kWasmI32]))
    .addLocals(kWasmI64, 5)  // 2..5 dead (dynamic + constant), 6 live (tests
                             // 32-bit Int64Lowering with inlined==true)
    .addBody([
      kExprLocalGet, 0, kExprI64SConvertI32, kExprLocalSet, 2,
      ...wasmI64Const(123n), kExprLocalSet, 3,
      kExprLocalGet, 0, kExprI64SConvertI32,
      ...wasmI64Const((37n << 32n) + 50n), kExprI64Add,
      kExprLocalSet, 6,
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprCallRef, funcRefT,
      kExprLocalGet, 6, kExprI32ConvertI64, kExprI32Add,
      kExprLocalGet, 6, ...wasmI64Const(32n), kExprI64ShrU, kExprI32ConvertI64,
      kExprI32Add,
    ]);

  let mainSig =
      makeSig([kWasmI32, kWasmI32, wasmRefType(funcRefT)], [kWasmI32]);
  builder.addFunction("main", mainSig)
    .addLocals(kWasmI32, 500)  // all 500 dead!
    .addBody([
      kExprLocalGet, 0,
      kExprLocalGet, 2,
      kExprCallFunction, callee.index,
      // Only param 1 is live across the inlined call.
      kExprLocalGet, 1,
      kExprI32Add,
    ]).exportFunc();

  let wasm = builder.instantiate().exports;
  // inc(10) + (10 + 50) + 37 + 100 = 11 + 97 + 100 = 208.
  assertEquals(11 + 97 + 100, wasm.main(10, 100, wasm.inc));
  %WasmTierUpFunction(wasm.main);
  assertEquals(11 + 97 + 100, wasm.main(10, 100, wasm.inc));
  if (%IsWasmTieringPredictable()) {
    assertTrue(%IsTurboFanFunction(wasm.main));
  }
  // Deopt inside inlined callee into caller with 500 dead locals!
  assertEquals(9 + 97 + 100, wasm.main(10, 100, wasm.dec));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
})();

(function TestCallIndirectWithDeadLocalsAndIfElse() {
  let builder = new WasmModuleBuilder();
  let sigIdx = builder.addType(kSig_i_i);
  let f0 = builder.addFunction("f0", sigIdx)
    .addBody([kExprLocalGet, 0, kExprI32Const, 2, kExprI32Mul]);
  let f1 = builder.addFunction("f1", sigIdx)
    .addBody([kExprLocalGet, 0, kExprI32Const, 3, kExprI32Mul]);
  let f2 = builder.addFunction("f2", sigIdx)
    .addBody([kExprLocalGet, 0, kExprI32Const, 4, kExprI32Mul]);
  builder.appendToTable([f0.index, f1.index, f2.index]);

  // local 2 (dead_both): overwritten in both then & else -> dead at call
  // local 3 (live_then): overwritten only in then -> live at call_indirect
  // local 4 (live_else): overwritten only in else -> live at call_indirect
  builder.addFunction("main", makeSig([kWasmI32, kWasmI32], [kWasmI32]))
    .addLocals(kWasmI32, 3)  // 2, 3, 4
    .addBody([
      kExprI32Const, 11, kExprLocalSet, 2,
      kExprI32Const, 22, kExprLocalSet, 3,
      kExprI32Const, 33, kExprLocalSet, 4,
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprCallIndirect, sigIdx, kTableZero,
      kExprLocalGet, 0,
      kExprIf, kWasmVoid,
        ...wasmI32Const(100), kExprLocalSet, 2,
        ...wasmI32Const(200), kExprLocalSet, 3,
      kExprElse,
        ...wasmI32Const(100), kExprLocalSet, 2,
        ...wasmI32Const(300), kExprLocalSet, 4,
      kExprEnd,
      kExprLocalGet, 2, kExprI32Add,
      kExprLocalGet, 3, kExprI32Add,
      kExprLocalGet, 4, kExprI32Add,
    ]).exportFunc();

  let wasm = builder.instantiate().exports;
  // x=5 (truthy): f0(5)=10 + 100 + 200 + 33 = 343
  assertEquals(343, wasm.main(5, 0));
  %WasmTierUpFunction(wasm.main);
  assertEquals(343, wasm.main(5, 0));
  if (%IsWasmTieringPredictable()) {
    assertTrue(%IsTurboFanFunction(wasm.main));
  }
  // Deopt with x=0 (falsy) and table idx=1: verifies local 3 (22) preserved!
  // f1(0)=0 + 100 + 22 + 300 = 422
  assertEquals(422, wasm.main(0, 1));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
  // Re-tier up and deopt with x=5 (truthy) and table idx=2: verifies local 4
  // (33) preserved! f2(5)=20 + 100 + 200 + 33 = 353.
  %WasmTierUpFunction(wasm.main);
  assertEquals(343, wasm.main(5, 0));
  assertEquals(353, wasm.main(5, 2));
  if (%IsWasmTieringPredictable()) {
    assertFalse(%IsTurboFanFunction(wasm.main));
  }
})();

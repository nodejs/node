// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wasmfx --expose-gc --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Test 1: Live GC reference used ONLY in a catch block around frameless
// suspend, exercised with GC while suspended and resumed via both resume_throw
// and resume_throw_ref. Passing the freshly allocated struct as a parameter
// (with no reference retained in the caller) prevents WasmLoadElimination from
// replacing struct.get with an untagged i32 and leaves child's suspended frame
// as its sole GC root.
(function TestLiveRefInSuspendCatchBlock() {
  let builder = new WasmModuleBuilder();
  let struct_type = builder.addStruct([makeField(kWasmI32, true)]);
  let sig_i_s =
      builder.addType(makeSig([wasmRefNullType(struct_type)], [kWasmI32]));
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_s = builder.addCont(sig_i_s);
  let cont_i_v = builder.addCont(sig_i_v);
  let suspend_tag = builder.addTag(kSig_v_v);
  let exn_tag = builder.addTag(kSig_v_i);
  let gc_index = builder.addImport('m', 'gc', kSig_v_v);

  let child = builder.addFunction('child', sig_i_s).addBody([
    kExprBlock, kWasmI32,
      kExprTryTable, kWasmVoid, 1, kCatchNoRef, exn_tag, 0,
        kExprSuspend, suspend_tag,
        // Normal return does not use param 0.
        kExprI32Const, 0,
        kExprReturn,
      kExprEnd,
      kExprUnreachable,
    kExprEnd,
    // Catch block adds caught value + field from live struct param 0.
    kExprLocalGet, 0,
    kGCPrefix, kExprStructGet, struct_type, 0,
    kExprI32Add,
  ]);
  builder.addDeclarativeElementSegment([child.index]);

  let make_exn =
      builder.addFunction('make_exn', makeSig([kWasmI32], [kWasmExnRef]))
          .addBody([
            kExprBlock, kExnRefCode,
              kExprTryTable, kWasmVoid, 1, kCatchAllRef, 0,
                kExprLocalGet, 0,
                kExprThrow, exn_tag,
              kExprEnd,
              kExprUnreachable,
            kExprEnd,
          ]);

  builder.addFunction('via_resume_throw', kSig_i_ii)
      .addLocals(wasmRefNullType(cont_i_v), 1)
      .addBody([
        kExprBlock, kWasmRef, cont_i_v,
          kExprLocalGet, 0,
          kGCPrefix, kExprStructNew, struct_type,
          kExprRefFunc, child.index,
          kExprContNew, cont_i_s,
          kExprResume, cont_i_s, 1, kOnSuspend, suspend_tag, 0,
          kExprUnreachable,
        kExprEnd,
        kExprLocalSet, 2,
        kExprCallFunction, gc_index,
        kExprLocalGet, 1,
        kExprLocalGet, 2,
        kExprResumeThrow, cont_i_v, exn_tag, 0,
      ]).exportFunc();

  builder.addFunction('via_resume_throw_ref', kSig_i_ii)
      .addLocals(wasmRefNullType(cont_i_v), 1)
      .addBody([
        kExprBlock, kWasmRef, cont_i_v,
          kExprLocalGet, 0,
          kGCPrefix, kExprStructNew, struct_type,
          kExprRefFunc, child.index,
          kExprContNew, cont_i_s,
          kExprResume, cont_i_s, 1, kOnSuspend, suspend_tag, 0,
          kExprUnreachable,
        kExprEnd,
        kExprLocalSet, 2,
        kExprCallFunction, gc_index,
        kExprLocalGet, 1,
        kExprCallFunction, make_exn.index,
        kExprLocalGet, 2,
        kExprResumeThrowRef, cont_i_v, 0,
      ]).exportFunc();

  builder.addFunction('via_resume_throw_ref_null', kSig_i_i)
      .addLocals(wasmRefNullType(cont_i_v), 1)
      .addBody([
        kExprBlock, kWasmRef, cont_i_v,
          kExprLocalGet, 0,
          kGCPrefix, kExprStructNew, struct_type,
          kExprRefFunc, child.index,
          kExprContNew, cont_i_s,
          kExprResume, cont_i_s, 1, kOnSuspend, suspend_tag, 0,
          kExprUnreachable,
        kExprEnd,
        kExprLocalSet, 1,
        kExprRefNull, kNullExnRefCode,
        kExprLocalGet, 1,
        kExprResumeThrowRef, cont_i_v, 0,
      ]).exportFunc();

  let instance = builder.instantiate({
    m: {
      gc: () => {
        gc({type: 'minor'});
        gc({type: 'major'});
      },
    },
  });
  assertEquals(52, instance.exports.via_resume_throw(40, 12));
  assertEquals(63, instance.exports.via_resume_throw_ref(50, 13));
  assertTraps(kTrapRethrowNull,
              () => instance.exports.via_resume_throw_ref_null(60));
})();

// Test 2: resume_throw and resume_throw_ref into a continuation suspended via
// `switch` (which still has a WASM_STACK_EXIT frame on top), verifying both
// caught and uncaught paths plus null exnref trapping.
(function TestResumeThrowOnSwitchedStack() {
  let builder = new WasmModuleBuilder();
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_v = builder.addCont(sig_i_v);
  let sig_i_c = builder.addType(makeSig([wasmRefNullType(cont_i_v)], [kWasmI32]));
  let cont_i_c = builder.addCont(sig_i_c);
  let switch_tag = builder.addTag(kSig_i_v);
  let exn_tag = builder.addTag(kSig_v_i);

  let g_cont = builder.addGlobal(wasmRefNullType(cont_i_v), true, false);

  // Target of switch: saves the received return-continuation into g_cont and
  // returns immediately.
  let receiver = builder.addFunction('receiver', sig_i_c).addBody([
    kExprLocalGet, 0,
    kExprGlobalSet, g_cont.index,
    kExprI32Const, 1,
  ]);
  builder.addDeclarativeElementSegment([receiver.index]);

  // Runs switch inside try_table; if resumed with exn_tag, catches and returns
  // the exception payload + 100.
  let switcher_caught = builder.addFunction('switcher_caught', sig_i_v).addBody([
    kExprBlock, kWasmI32,
      kExprTryTable, kWasmVoid, 1, kCatchNoRef, exn_tag, 0,
        kExprRefFunc, receiver.index,
        kExprContNew, cont_i_c,
        kExprSwitch, cont_i_c, switch_tag,
        kExprI32Const, 0,
        kExprReturn,
      kExprEnd,
      kExprUnreachable,
    kExprEnd,
    ...wasmI32Const(100),
    kExprI32Add,
  ]);
  builder.addDeclarativeElementSegment([switcher_caught.index]);

  let switcher_uncaught =
      builder.addFunction('switcher_uncaught', sig_i_v).addBody([
        kExprRefFunc, receiver.index,
        kExprContNew, cont_i_c,
        kExprSwitch, cont_i_c, switch_tag,
        kExprI32Const, 0,
      ]);
  builder.addDeclarativeElementSegment([switcher_uncaught.index]);

  let make_exn =
      builder.addFunction('make_exn', makeSig([kWasmI32], [kWasmExnRef]))
          .addBody([
            kExprBlock, kExnRefCode,
              kExprTryTable, kWasmVoid, 1, kCatchAllRef, 0,
                kExprLocalGet, 0,
                kExprThrow, exn_tag,
              kExprEnd,
              kExprUnreachable,
            kExprEnd,
          ]);

  let start_switch = builder.addFunction('start_switch', kSig_i_i).addBody([
    kExprLocalGet, 0,
    kExprIf, kWasmI32,
      kExprRefFunc, switcher_caught.index,
      kExprContNew, cont_i_v,
      kExprResume, cont_i_v, 1, kOnSwitch, switch_tag,
    kExprElse,
      kExprRefFunc, switcher_uncaught.index,
      kExprContNew, cont_i_v,
      kExprResume, cont_i_v, 1, kOnSwitch, switch_tag,
    kExprEnd,
  ]);

  builder.addFunction('switch_then_resume_throw_caught', kSig_i_i).addBody([
    kExprI32Const, 1,
    kExprCallFunction, start_switch.index,
    kExprDrop,
    kExprLocalGet, 0,
    kExprGlobalGet, g_cont.index,
    kExprResumeThrow, cont_i_v, exn_tag, 0,
  ]).exportFunc();

  builder.addFunction('switch_then_resume_throw_ref_caught', kSig_i_i).addBody([
    kExprI32Const, 1,
    kExprCallFunction, start_switch.index,
    kExprDrop,
    kExprLocalGet, 0,
    kExprCallFunction, make_exn.index,
    kExprGlobalGet, g_cont.index,
    kExprResumeThrowRef, cont_i_v, 0,
  ]).exportFunc();

  builder.addFunction('switch_then_resume_throw_uncaught', kSig_i_i).addBody([
    kExprI32Const, 0,
    kExprCallFunction, start_switch.index,
    kExprDrop,
    kExprBlock, kWasmI32,
      kExprTryTable, kWasmVoid, 1, kCatchNoRef, exn_tag, 0,
        kExprLocalGet, 0,
        kExprGlobalGet, g_cont.index,
        kExprResumeThrow, cont_i_v, exn_tag, 0,
        kExprDrop,
        kExprUnreachable,
      kExprEnd,
      kExprUnreachable,
    kExprEnd,
  ]).exportFunc();

  builder.addFunction('switch_then_resume_throw_ref_uncaught', kSig_i_i)
      .addBody([
        kExprI32Const, 0,
        kExprCallFunction, start_switch.index,
        kExprDrop,
        kExprBlock, kWasmI32,
          kExprTryTable, kWasmVoid, 1, kCatchNoRef, exn_tag, 0,
            kExprLocalGet, 0,
            kExprCallFunction, make_exn.index,
            kExprGlobalGet, g_cont.index,
            kExprResumeThrowRef, cont_i_v, 0,
            kExprDrop,
            kExprUnreachable,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
      ]).exportFunc();

  builder.addFunction('switch_then_resume_throw_ref_null', kSig_i_v).addBody([
    kExprI32Const, 1,
    kExprCallFunction, start_switch.index,
    kExprDrop,
    kExprRefNull, kNullExnRefCode,
    kExprGlobalGet, g_cont.index,
    kExprResumeThrowRef, cont_i_v, 0,
  ]).exportFunc();

  let instance = builder.instantiate();
  assertEquals(123, instance.exports.switch_then_resume_throw_caught(23));
  assertEquals(145, instance.exports.switch_then_resume_throw_ref_caught(45));
  assertEquals(67, instance.exports.switch_then_resume_throw_uncaught(67));
  assertEquals(89, instance.exports.switch_then_resume_throw_ref_uncaught(89));
  assertTraps(kTrapRethrowNull,
              () => instance.exports.switch_then_resume_throw_ref_null());
})();

// Test 3: A Wasm function containing `suspend` inlined into a caller inside
// `try_table` (exercises mode_ == kInlinedWithCatch for frameless suspend).
(function TestInlinedSuspendInsideTryTable() {
  let builder = new WasmModuleBuilder();
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_v = builder.addCont(sig_i_v);
  let suspend_tag = builder.addTag(kSig_v_v);
  let exn_tag = builder.addTag(kSig_v_i);

  let do_suspend = builder.addFunction('do_suspend', kSig_v_v).addBody([
    kExprSuspend, suspend_tag,
  ]);

  let child = builder.addFunction('child', sig_i_v).addBody([
    kExprBlock, kWasmI32,
      kExprTryTable, kWasmVoid, 1, kCatchNoRef, exn_tag, 0,
        kExprCallFunction, do_suspend.index,
        kExprI32Const, 1,
        kExprReturn,
      kExprEnd,
      kExprUnreachable,
    kExprEnd,
    kExprI32Const, 5,
    kExprI32Add,
  ]).exportFunc();
  builder.addDeclarativeElementSegment([child.index]);

  builder.addFunction('run_normal', kSig_i_v).addBody([
    kExprBlock, kWasmRef, cont_i_v,
      kExprRefFunc, child.index,
      kExprContNew, cont_i_v,
      kExprResume, cont_i_v, 1, kOnSuspend, suspend_tag, 0,
      kExprUnreachable,
    kExprEnd,
    kExprResume, cont_i_v, 0,
  ]).exportFunc();

  builder.addFunction('run_throw', kSig_i_i)
      .addLocals(wasmRefNullType(cont_i_v), 1)
      .addBody([
        kExprBlock, kWasmRef, cont_i_v,
          kExprRefFunc, child.index,
          kExprContNew, cont_i_v,
          kExprResume, cont_i_v, 1, kOnSuspend, suspend_tag, 0,
          kExprUnreachable,
        kExprEnd,
        kExprLocalSet, 1,
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kExprResumeThrow, cont_i_v, exn_tag, 0,
      ]).exportFunc();

  let instance = builder.instantiate();
  // Warm up `child` in Liftoff to collect direct-call feedback, then tier up so
  // `do_suspend` is inlined into `child`'s `try_table`.
  assertEquals(1, instance.exports.run_normal());
  %WasmTierUpFunction(instance.exports.child);
  assertEquals(1, instance.exports.run_normal());
  assertEquals(35, instance.exports.run_throw(30));
})();

// Test 4: Unhandled suspend traps from a secondary stack (exercises the trap
// path in frameless WasmFXSuspend when suspend_wasmfx_stack returns nullptr,
// including source position and cross-stack trace unwinding).
(function TestUnhandledSuspendTrap() {
  let builder = new WasmModuleBuilder();
  let sig_v_v = builder.addType(kSig_v_v);
  let cont_v_v = builder.addCont(sig_v_v);
  let tag0 = builder.addTag(kSig_v_v);
  let tag1 = builder.addTag(kSig_v_v);

  let child = builder.addFunction('child', sig_v_v).addBody([
    kExprSuspend, tag1,
  ]);
  builder.addDeclarativeElementSegment([child.index]);

  builder.addFunction('main', kSig_v_v).addBody([
    kExprBlock, kWasmRef, cont_v_v,
      kExprRefFunc, child.index,
      kExprContNew, cont_v_v,
      kExprResume, cont_v_v, 1, kOnSuspend, tag0, 0,
      kExprReturn,
    kExprEnd,
    kExprDrop,
  ]).exportFunc();

  let instance = builder.instantiate();
  let caught = null;
  try {
    instance.exports.main();
  } catch (e) {
    caught = e;
  }
  assertInstanceof(caught, WebAssembly.RuntimeError);
  assertMatches(/WasmFX: unhandled suspend/, caught.message);
  assertTrue(caught.stack.includes('child'), caught.stack);
  assertTrue(caught.stack.includes('main'), caught.stack);
})();

// Test 5: Both WasmLoadElimination (mutable GC struct field) and
// LateLoadElimination (mutable Wasm global) must invalidate across frameless
// suspend.
(function TestLoadEliminationAcrossSuspend() {
  let builder = new WasmModuleBuilder();
  let struct_type = builder.addStruct([makeField(kWasmI32, true)]);
  let g_val = builder.addGlobal(kWasmI32, true, false);
  let sig_i_s =
      builder.addType(makeSig([wasmRefNullType(struct_type)], [kWasmI32]));
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_s = builder.addCont(sig_i_s);
  let cont_i_v = builder.addCont(sig_i_v);
  let suspend_tag = builder.addTag(kSig_v_v);

  let child = builder.addFunction('child', sig_i_s)
      .addLocals(kWasmI32, 1)
      .addBody([
        // Pre-load mutable struct field (WasmLoadElimination) and mutable Wasm
        // global (LateLoadElimination) before suspend.
        kExprLocalGet, 0,
        kGCPrefix, kExprStructGet, struct_type, 0,
        kExprGlobalGet, g_val.index,
        kExprI32Add,
        kExprLocalSet, 1,

        kExprSuspend, suspend_tag,

        // Reload both after resuming; must observe mutations made by handler.
        kExprLocalGet, 1,
        kExprLocalGet, 0,
        kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
        kExprGlobalGet, g_val.index,
        kExprI32Add,
      ]);
  builder.addDeclarativeElementSegment([child.index]);

  builder.addFunction('main', kSig_i_v)
      .addLocals(wasmRefNullType(struct_type), 1)
      .addBody([
        kExprI32Const, 1,
        kGCPrefix, kExprStructNew, struct_type,
        kExprLocalSet, 0,
        kExprI32Const, 2,
        kExprGlobalSet, g_val.index,

        kExprBlock, kWasmRef, cont_i_v,
          kExprLocalGet, 0,
          kExprRefFunc, child.index,
          kExprContNew, cont_i_s,
          kExprResume, cont_i_s, 1, kOnSuspend, suspend_tag, 0,
          kExprUnreachable,
        kExprEnd,
        // Mutate struct field to 11 and global g_val to 102 before resume.
        kExprLocalGet, 0,
        kExprI32Const, 11,
        kGCPrefix, kExprStructSet, struct_type, 0,
        ...wasmI32Const(102),
        kExprGlobalSet, g_val.index,
        kExprResume, cont_i_v, 0,
      ]).exportFunc();

  let instance = builder.instantiate();
  // Pre-suspend sum = 1 + 2 = 3; post-resume sum = 11 + 102 = 113; total = 116.
  assertEquals(116, instance.exports.main());
})();

// Test 6: Tag return values unpacked from the arg_buffer returned by
// WasmFXSuspend (exercising a GC reference allocated before GC and both
// `resume` and `switch` delivering arg_buffer in rax to resume_label).
(function TestSuspendTagReturnsViaResultBuffer() {
  let builder = new WasmModuleBuilder();
  let struct_type = builder.addStruct([makeField(kWasmI32, false)]);
  let ref_s = wasmRefNullType(struct_type);
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_v = builder.addCont(sig_i_v);
  let tag = builder.addTag(makeSig([kWasmI32], [kWasmI32, ref_s, kWasmI64]));
  let sig_i_tag_rets =
      builder.addType(makeSig([kWasmI32, ref_s, kWasmI64], [kWasmI32]));
  let cont_resumed = builder.addCont(sig_i_tag_rets);
  let sig_i_i64 = builder.addType(makeSig([kWasmI64], [kWasmI32]));
  let cont_bound = builder.addCont(sig_i_i64);

  let switch_tag = builder.addTag(kSig_i_v);
  let sw_suspend_tag = builder.addTag(
      makeSig([kWasmI32], [kWasmI32, ref_s, kWasmI64, wasmRefNullType(cont_i_v)]));
  let sig_sw_resumed = builder.addType(
      makeSig([kWasmI32, ref_s, kWasmI64, wasmRefNullType(cont_i_v)], [kWasmI32]));
  let cont_sw_resumed = builder.addCont(sig_sw_resumed);
  let g_sw_cont =
      builder.addGlobal(wasmRefNullType(cont_sw_resumed), true, false);
  let g_sw_arg = builder.addGlobal(kWasmI32, true, false);
  let gc_index = builder.addImport('m', 'gc', kSig_v_v);

  let child_resume = builder.addFunction('child_resume', sig_i_v)
      .addLocals(kWasmI32, 1)
      .addBody([
        kExprI32Const, 7,
        kExprSuspend, tag,
        // Stack: [i32, ref_s, i64]
        kExprI32ConvertI64,
        kExprLocalSet, 0,
        kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
        kExprLocalGet, 0,
        kExprI32Add,
      ]);
  builder.addDeclarativeElementSegment([child_resume.index]);

  let child_switch = builder.addFunction('child_switch', sig_i_v)
      .addLocals(kWasmI32, 1)
      .addBody([
        kExprI32Const, 9,
        kExprSuspend, sw_suspend_tag,
        // Stack: [i32, ref_s, i64, cont_i_v]
        kExprDrop,
        kExprI32ConvertI64,
        kExprLocalSet, 0,
        kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
        kExprLocalGet, 0,
        kExprI32Add,
      ]);
  builder.addDeclarativeElementSegment([child_switch.index]);

  let switcher = builder.addFunction('switcher', sig_i_v)
      .addLocals(ref_s, 1)
      .addBody([
        // Allocate struct before GC, then deliver it via `switch` directly to
        // child_switch's frameless suspend resume_label.
        kExprI32Const, 25,
        kGCPrefix, kExprStructNew, struct_type,
        kExprLocalSet, 0,
        kExprCallFunction, gc_index,
        kExprGlobalGet, g_sw_arg.index,
        kExprI32Const, 10,
        kExprI32Add,
        kExprLocalGet, 0,
        kExprI64Const, 35,
        kExprGlobalGet, g_sw_cont.index,
        kExprSwitch, cont_sw_resumed, switch_tag,
        kExprUnreachable,
      ]);
  builder.addDeclarativeElementSegment([switcher.index]);

  builder.addFunction('via_resume', kSig_i_v)
      .addLocals(wasmRefNullType(cont_resumed), 1)
      .addLocals(wasmRefNullType(cont_bound), 1)
      .addLocals(kWasmI32, 1)
      .addBody([
        kExprBlock,
          builder.addType(makeSig([], [kWasmI32, wasmRefNullType(cont_resumed)])),
          kExprRefFunc, child_resume.index,
          kExprContNew, cont_i_v,
          kExprResume, cont_i_v, 1, kOnSuspend, tag, 0,
          kExprUnreachable,
        kExprEnd,
        kExprLocalSet, 0,
        kExprLocalSet, 2,
        // Allocate struct and bind (i32, ref_s) BEFORE GC so the bound ref in
        // arg_buffer must survive GC before resume.
        kExprLocalGet, 2,
        kExprI32Const, 10,
        kExprI32Add,
        kExprI32Const, 20,
        kGCPrefix, kExprStructNew, struct_type,
        kExprLocalGet, 0,
        kExprContBind, cont_resumed, cont_bound,
        kExprLocalSet, 1,
        kExprCallFunction, gc_index,
        kExprI64Const, 30,
        kExprLocalGet, 1,
        kExprResume, cont_bound, 0,
      ]).exportFunc();

  builder.addFunction('via_switch', kSig_i_v)
      .addBody([
        kExprBlock,
          builder.addType(
              makeSig([], [kWasmI32, wasmRefNullType(cont_sw_resumed)])),
          kExprRefFunc, child_switch.index,
          kExprContNew, cont_i_v,
          kExprResume, cont_i_v, 1, kOnSuspend, sw_suspend_tag, 0,
          kExprUnreachable,
        kExprEnd,
        kExprGlobalSet, g_sw_cont.index,
        kExprGlobalSet, g_sw_arg.index,
        kExprRefFunc, switcher.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 1, kOnSwitch, switch_tag,
      ]).exportFunc();

  let instance = builder.instantiate({
    m: {
      gc: () => {
        gc({type: 'minor'});
        gc({type: 'major'});
      },
    },
  });
  // via_resume: (7 + 10) + 20 + 30 = 67.
  assertEquals(67, instance.exports.via_resume());
  // via_switch: (9 + 10) + 25 + 35 = 79.
  assertEquals(79, instance.exports.via_switch());
})();

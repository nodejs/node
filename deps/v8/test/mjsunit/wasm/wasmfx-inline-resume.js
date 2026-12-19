// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wasmfx --expose-gc --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Test 1: A GC object live ONLY in an effect handler (not on the normal return
// path) must be kept in the safepoint map at an inlined resume site. Returning
// the struct reference itself prevents WasmLoadElimination from replacing the
// read with the untagged i32 input.
(function TestLiveRefOnlyInEffectHandler() {
  let builder = new WasmModuleBuilder();
  let struct_type = builder.addStruct([makeField(kWasmI32, true)]);
  let sig_v_v = builder.addType(kSig_v_v);
  let cont_index = builder.addCont(sig_v_v);
  let tag_index = builder.addTag(kSig_v_v);
  let gc_index = builder.addImport('m', 'gc', kSig_v_v);

  let child = builder.addFunction('child', kSig_v_v).addBody([
    kExprCallFunction, gc_index,
    kExprSuspend, tag_index,
  ]);
  builder.addDeclarativeElementSegment([child.index]);

  builder.addFunction('get', makeSig([wasmRefNullType(struct_type)], [kWasmI32]))
      .addBody([
        kExprLocalGet, 0,
        kGCPrefix, kExprStructGet, struct_type, 0,
      ]).exportFunc();

  builder.addFunction('main', makeSig([kWasmI32], [wasmRefNullType(struct_type)]))
      .addLocals(wasmRefNullType(struct_type), 1)
      .addBody([
        kExprLocalGet, 0,
        kGCPrefix, kExprStructNew, struct_type,
        kExprLocalSet, 1,
        kExprBlock, kWasmRef, cont_index,
          kExprRefFunc, child.index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 1, kOnSuspend, tag_index, 0,
          // Normal return path does NOT use local 1.
          kExprRefNull, struct_type,
          kExprReturn,
        kExprEnd,
        kExprDrop,
        // Effect handler path returns local 1 after GC ran on the child stack.
        kExprLocalGet, 1,
      ]).exportFunc();

  let instance = builder.instantiate({
    m: {
      gc: () => {
        gc({type: 'minor'});
        gc({type: 'major'});
      },
    },
  });
  assertEquals(42, instance.exports.get(instance.exports.main(42)));
})();

// Test 2: A GC object live ONLY in an exception catch block around resume.
(function TestLiveRefOnlyInCatchBlock() {
  let builder = new WasmModuleBuilder();
  let struct_type = builder.addStruct([makeField(kWasmI32, true)]);
  let sig_v_v = builder.addType(kSig_v_v);
  let cont_index = builder.addCont(sig_v_v);
  let exn_tag = builder.addTag(kSig_v_v);
  let gc_index = builder.addImport('m', 'gc', kSig_v_v);

  let child = builder.addFunction('child', kSig_v_v).addBody([
    kExprCallFunction, gc_index,
    kExprThrow, exn_tag,
  ]);
  builder.addDeclarativeElementSegment([child.index]);

  builder.addFunction('get', makeSig([wasmRefNullType(struct_type)], [kWasmI32]))
      .addBody([
        kExprLocalGet, 0,
        kGCPrefix, kExprStructGet, struct_type, 0,
      ]).exportFunc();

  builder.addFunction('main', makeSig([kWasmI32], [wasmRefNullType(struct_type)]))
      .addLocals(wasmRefNullType(struct_type), 1)
      .addBody([
        kExprLocalGet, 0,
        kGCPrefix, kExprStructNew, struct_type,
        kExprLocalSet, 1,
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1, kCatchNoRef, exn_tag, 0,
            kExprRefFunc, child.index,
            kExprContNew, cont_index,
            kExprResume, cont_index, 0,
            kExprRefNull, struct_type,
            kExprReturn,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprLocalGet, 1,
      ]).exportFunc();

  let instance = builder.instantiate({
    m: {
      gc: () => {
        gc({type: 'minor'});
        gc({type: 'major'});
      },
    },
  });
  assertEquals(99, instance.exports.get(instance.exports.main(99)));
})();

// Test 3: A Wasm function containing `resume` inlined into a caller inside
// `try_table` (exercises mode_ == kInlinedWithCatch).
(function TestInlinedResumeInsideTryTable() {
  let builder = new WasmModuleBuilder();
  let sig_i_i = builder.addType(kSig_i_i);
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_i = builder.addCont(sig_i_i);
  let cont_i_v = builder.addCont(sig_i_v);
  let exn_tag = builder.addTag(kSig_v_i);
  let suspend_tag = builder.addTag(kSig_v_v);

  let child = builder.addFunction('child', sig_i_i).addBody([
    kExprLocalGet, 0,
    kExprI32Eqz,
    kExprIf, kWasmVoid,
      ...wasmI32Const(77),
      kExprThrow, exn_tag,
    kExprEnd,
    kExprLocalGet, 0,
    kExprI32Const, 1,
    kExprI32Eq,
    kExprIf, kWasmVoid,
      kExprSuspend, suspend_tag,
    kExprEnd,
    kExprLocalGet, 0,
    kExprI32Const, 10,
    kExprI32Add,
  ]);
  builder.addDeclarativeElementSegment([child.index]);

  let helper = builder.addFunction('helper', kSig_i_i).addBody([
    kExprBlock, kWasmRef, cont_i_v,
      kExprLocalGet, 0,
      kExprRefFunc, child.index,
      kExprContNew, cont_i_i,
      kExprResume, cont_i_i, 1, kOnSuspend, suspend_tag, 0,
      kExprReturn,
    kExprEnd,
    kExprDrop,
    kExprI32Const, 55,
  ]);

  builder.addFunction('main', kSig_i_i).addBody([
    kExprBlock, kWasmI32,
      kExprTryTable, kWasmI32, 1, kCatchNoRef, exn_tag, 0,
        kExprLocalGet, 0,
        kExprCallFunction, helper.index,
      kExprEnd,
    kExprEnd,
  ]).exportFunc();

  let instance = builder.instantiate();
  // Warm up main in Liftoff to collect direct-call feedback, then tier up so
  // `helper` is inlined into `main`'s `try_table`.
  assertEquals(12, instance.exports.main(2));
  %WasmTierUpFunction(instance.exports.main);
  // Normal return: 2 + 10 = 12.
  assertEquals(12, instance.exports.main(2));
  // Suspend handled inside inlined helper: 55.
  assertEquals(55, instance.exports.main(1));
  // Exception thrown from child, caught by caller's try_table: 77.
  assertEquals(77, instance.exports.main(0));
})();

// Test 4: Both WasmLoadElimination (mutable GC struct field) and
// LateLoadElimination (mutable Wasm global) must invalidate across inlined
// resume on both normal-return and effect-handler paths. The continuation is
// allocated before the pre-loads so no CallOp (such as cont.new) runs between
// the pre-loads and kExprResume.
(function TestLoadEliminationAcrossResume() {
  let builder = new WasmModuleBuilder();
  let struct_type = builder.addStruct([makeField(kWasmI32, true)]);
  let g_struct = builder.addGlobal(wasmRefNullType(struct_type), true, false);
  let g_val = builder.addGlobal(kWasmI32, true, false);
  let sig_v_i = builder.addType(kSig_v_i);
  let sig_v_v = builder.addType(kSig_v_v);
  let cont_v_i = builder.addCont(sig_v_i);
  let cont_v_v = builder.addCont(sig_v_v);
  let suspend_tag = builder.addTag(kSig_v_v);

  let child = builder.addFunction('child', sig_v_i).addBody([
    // Mutate struct field 0 (+10) and mutable Wasm global g_val (+100).
    kExprGlobalGet, g_struct.index,
    kExprGlobalGet, g_struct.index,
    kGCPrefix, kExprStructGet, struct_type, 0,
    kExprI32Const, 10,
    kExprI32Add,
    kGCPrefix, kExprStructSet, struct_type, 0,

    kExprGlobalGet, g_val.index,
    ...wasmI32Const(100),
    kExprI32Add,
    kExprGlobalSet, g_val.index,

    kExprLocalGet, 0,
    kExprIf, kWasmVoid,
      kExprSuspend, suspend_tag,
    kExprEnd,
  ]);
  builder.addDeclarativeElementSegment([child.index]);

  builder.addFunction('main', kSig_i_i)
      .addLocals(kWasmI32, 1)
      .addLocals(wasmRefNullType(struct_type), 1)
      .addLocals(wasmRefNullType(cont_v_i), 1)
      .addBody([
        kExprI32Const, 1,
        kGCPrefix, kExprStructNew, struct_type,
        kExprLocalTee, 2,
        kExprGlobalSet, g_struct.index,
        kExprI32Const, 2,
        kExprGlobalSet, g_val.index,

        // Allocate the continuation BEFORE pre-loads so no CallOp invalidates
        // load elimination between the pre-loads and kExprResume.
        kExprRefFunc, child.index,
        kExprContNew, cont_v_i,
        kExprLocalSet, 3,

        // Pre-load both mutable struct field (WasmLoadElimination) and mutable
        // Wasm global (LateLoadElimination) before resume.
        kExprLocalGet, 2,
        kGCPrefix, kExprStructGet, struct_type, 0,
        kExprGlobalGet, g_val.index,
        kExprI32Add,
        kExprLocalSet, 1,

        kExprBlock, kWasmRef, cont_v_v,
          kExprLocalGet, 0,
          kExprLocalGet, 3,
          kExprResume, cont_v_i, 1, kOnSuspend, suspend_tag, 0,
          // Normal return path: reload both and add to pre-load sum.
          kExprLocalGet, 1,
          kExprLocalGet, 2,
          kGCPrefix, kExprStructGet, struct_type, 0,
          kExprI32Add,
          kExprGlobalGet, g_val.index,
          kExprI32Add,
          kExprReturn,
        kExprEnd,
        kExprDrop,
        // Effect handler path: reload both and add to pre-load sum.
        kExprLocalGet, 1,
        kExprLocalGet, 2,
        kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
        kExprGlobalGet, g_val.index,
        kExprI32Add,
      ]).exportFunc();

  let instance = builder.instantiate();
  // Pre-load sum = 1 + 2 = 3; post-mutation sum = 11 + 102 = 113; total = 116.
  assertEquals(116, instance.exports.main(0));
  assertEquals(116, instance.exports.main(1));
})();

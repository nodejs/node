// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wasmfx --wasm-stringref --wasm-random-rescheduling
// Flags: --max-semi-space-size=1 --verify-heap

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

function makeIterOps(count, str_local, sum_local) {
  const create = [];
  const consume = [];
  for (let i = 0; i < count; i++) {
    create.push(kExprLocalGet, str_local, ...GCInstr(kExprStringAsIter));
    consume.push(
        ...GCInstr(kExprStringViewIterNext),
        kExprLocalGet, sum_local, kExprI32Add, kExprLocalSet, sum_local);
  }
  return [create, consume];
}

// Subtest 1: `cont.bind` must not allow allocating ops (like `string.as_iter`)
// to be scheduled between storing bound reference arguments into `arg_buffer`
// and calling `wasm_cont_bind`. Uses young-gen structs (not immovable nulls)
// and verifies their fields after resuming so both store-before-bind ordering
// and `CanDoRawHeapAccess()` anchoring are exercised.
(function TestContBindRescheduling() {
  const builder = new WasmModuleBuilder();
  const struct_type = builder.addStruct([makeField(kWasmI32, true)]);
  const ref_struct = wasmRefType(struct_type);

  const sig_i_v = builder.addType(kSig_i_v);
  const sig_i_4r = builder.addType(
      makeSig([ref_struct, ref_struct, ref_struct, ref_struct], [kWasmI32]));
  const sig_4r_4l = builder.addType(makeSig(
      [kWasmI64, kWasmI64, kWasmI64, kWasmI64],
      [ref_struct, ref_struct, ref_struct, ref_struct]));
  const cont_i_v = builder.addCont(sig_i_v);
  const cont_i_4r = builder.addCont(sig_i_4r);
  const sig_i_s =
      builder.addType(makeSig([wasmRefType(kWasmStringRef)], [kWasmI32]));
  const sig_block = builder.addType(makeSig(
      [],
      [kWasmI64, kWasmI64, kWasmI64, kWasmI64, wasmRefType(cont_i_4r)]));

  const tag = builder.addTag(sig_4r_4l);
  const g_cont = builder.addGlobal(wasmRefNullType(cont_i_v), true, false);

  // Poison `arg_buffer` with odd 64-bit values resembling HeapObject pointers,
  // suspend on `tag`, and sum the four bound structs once resumed.
  const poison = 0x4141414141414141n;
  const suspender = builder.addFunction('suspender', sig_i_v)
      .addLocals(wasmRefNullType(struct_type), 4)
      .addBody([
        ...wasmI64Const(poison),
        ...wasmI64Const(poison),
        ...wasmI64Const(poison),
        ...wasmI64Const(poison),
        kExprSuspend, tag,
        kExprLocalSet, 3,
        kExprLocalSet, 2,
        kExprLocalSet, 1,
        kExprLocalSet, 0,
        kExprLocalGet, 0, kGCPrefix, kExprStructGet, struct_type, 0,
        kExprLocalGet, 1, kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
        kExprLocalGet, 2, kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
        kExprLocalGet, 3, kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
      ]);
  builder.addDeclarativeElementSegment([suspender.index]);

  const kNumIters = 40;
  const [iter_create, iter_consume] = makeIterOps(kNumIters, 0, 2);

  builder.addFunction('main', sig_i_s)
      .addLocals(wasmRefNullType(cont_i_4r), 1)
      .addLocals(kWasmI32, 1)
      .addBody([
        kExprBlock, sig_block,
          kExprRefFunc, suspender.index,
          kExprContNew, cont_i_v,
          kExprResume, cont_i_v, 1, kOnSuspend, tag, 0,
          kExprReturn,
        kExprEnd,
        kExprLocalSet, 1,
        kExprDrop, kExprDrop, kExprDrop, kExprDrop,
        ...wasmI32Const(10), kGCPrefix, kExprStructNew, struct_type,
        ...wasmI32Const(20), kGCPrefix, kExprStructNew, struct_type,
        ...wasmI32Const(30), kGCPrefix, kExprStructNew, struct_type,
        ...wasmI32Const(40), kGCPrefix, kExprStructNew, struct_type,
        kExprLocalGet, 1,
        kExprContBind, cont_i_4r, cont_i_v,
        kExprGlobalSet, g_cont.index,
        ...iter_create,
        ...iter_consume,
        kExprGlobalGet, g_cont.index,
        kExprResume, cont_i_v, 0,
        kExprLocalGet, 2,
        kExprI32Add,
      ])
      .exportFunc();

  const instance = builder.instantiate();
  const expected = 100 + kNumIters * 'h'.charCodeAt(0);
  for (let i = 0; i < 2500; i++) {
    assertEquals(expected, instance.exports.main('hello'));
  }
})();

// Subtest 2: Off-heap tagged loads unpacking `suspend` tag returns from
// `arg_buffer` must not be separated from `WasmFXSuspend` by allocating ops
// that can trigger a moving GC.
(function TestSuspendUnpackRescheduling() {
  const builder = new WasmModuleBuilder();
  const struct_type = builder.addStruct([makeField(kWasmI32, true)]);
  const ref_struct = wasmRefType(struct_type);

  const sig_i_4r = builder.addType(
      makeSig([ref_struct, ref_struct, ref_struct, ref_struct], [kWasmI32]));
  const sig_4r_v = builder.addType(
      makeSig([], [ref_struct, ref_struct, ref_struct, ref_struct]));
  const sig_i_s =
      builder.addType(makeSig([wasmRefType(kWasmStringRef)], [kWasmI32]));
  const cont_i_s = builder.addCont(sig_i_s);
  const cont_i_4r = builder.addCont(sig_i_4r);
  const tag = builder.addTag(sig_4r_v);
  const sig_block = builder.addType(makeSig([], [wasmRefType(cont_i_4r)]));

  const g0 = builder.addGlobal(wasmRefNullType(struct_type), true, false);
  const g1 = builder.addGlobal(wasmRefNullType(struct_type), true, false);
  const g2 = builder.addGlobal(wasmRefNullType(struct_type), true, false);
  const g3 = builder.addGlobal(wasmRefNullType(struct_type), true, false);

  const kNumIters = 40;
  const [iter_create, iter_consume] = makeIterOps(kNumIters, 0, 1);

  const worker = builder.addFunction('worker', sig_i_s)
      .addLocals(kWasmI32, 1)
      .addBody([
        kExprSuspend, tag,
        kExprGlobalSet, g3.index,
        kExprGlobalSet, g2.index,
        kExprGlobalSet, g1.index,
        kExprGlobalSet, g0.index,
        ...iter_create,
        ...iter_consume,
        kExprGlobalGet, g0.index, kGCPrefix, kExprStructGet, struct_type, 0,
        kExprGlobalGet, g1.index, kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
        kExprGlobalGet, g2.index, kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
        kExprGlobalGet, g3.index, kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
        kExprLocalGet, 1,
        kExprI32Add,
      ]);
  builder.addDeclarativeElementSegment([worker.index]);

  builder.addFunction('main', sig_i_s)
      .addLocals(wasmRefNullType(cont_i_4r), 1)
      .addBody([
        kExprBlock, sig_block,
          kExprLocalGet, 0,
          kExprRefFunc, worker.index,
          kExprContNew, cont_i_s,
          kExprResume, cont_i_s, 1, kOnSuspend, tag, 0,
          kExprReturn,
        kExprEnd,
        kExprLocalSet, 1,
        ...wasmI32Const(11), kGCPrefix, kExprStructNew, struct_type,
        ...wasmI32Const(22), kGCPrefix, kExprStructNew, struct_type,
        ...wasmI32Const(33), kGCPrefix, kExprStructNew, struct_type,
        ...wasmI32Const(44), kGCPrefix, kExprStructNew, struct_type,
        kExprLocalGet, 1,
        kExprResume, cont_i_4r, 0,
      ])
      .exportFunc();

  const instance = builder.instantiate();
  const expected = 110 + kNumIters * 'h'.charCodeAt(0);
  for (let i = 0; i < 2500; i++) {
    assertEquals(expected, instance.exports.main('hello'));
  }
})();

// Subtest 3: Exercise tagged struct passing and return unpacking across
// `switch` and `resume` with `string.as_iter` allocations in the same basic
// block as the buffer accesses and calls.
(function TestResumeAndSwitchRescheduling() {
  const builder = new WasmModuleBuilder();
  const struct_type = builder.addStruct([makeField(kWasmI32, true)]);
  const ref_struct = wasmRefType(struct_type);
  const ref_str = wasmRefType(kWasmStringRef);

  builder.startRecGroup();
  const sig_r_s = builder.addType(makeSig([ref_str], [ref_struct]));
  const sig_r_r = builder.addType(makeSig([ref_struct], [ref_struct]));
  const cont_r_s = builder.addCont(sig_r_s);
  const cont_r_r = builder.addCont(sig_r_r);
  const sig_r_r_c = builder.addType(
      makeSig([ref_str, ref_struct, wasmRefType(cont_r_r)], [ref_struct]));
  const cont_r_r_c = builder.addCont(sig_r_r_c);
  builder.endRecGroup();

  const switch_tag = builder.addTag(makeSig([], [ref_struct]));
  const suspend_tag = builder.addTag(makeSig([ref_struct], [ref_struct]));
  const sig_block =
      builder.addType(makeSig([], [ref_struct, wasmRefType(cont_r_r)]));
  const sig_i_s = builder.addType(makeSig([ref_str], [kWasmI32]));

  const g_res = builder.addGlobal(wasmRefNullType(struct_type), true, false);

  const kNumIters = 20;

  const target_fn = builder.addFunction('target', sig_r_r_c)
      .addBody([
        kExprLocalGet, 1, kGCPrefix, kExprStructGet, struct_type, 0,
        ...wasmI32Const(5), kExprI32Add,
        kGCPrefix, kExprStructNew, struct_type,
        kExprLocalGet, 2,
        kExprResume, cont_r_r, 0,
      ]);

  const [a_create, a_consume] = makeIterOps(kNumIters, 0, 1);
  const starter_fn = builder.addFunction('starter', sig_r_s)
      .addLocals(kWasmI32, 1)
      .addLocals(wasmRefNullType(struct_type), 1)
      .addBody([
        kExprLocalGet, 0,
        ...wasmI32Const(7), kGCPrefix, kExprStructNew, struct_type,
        kExprRefFunc, target_fn.index,
        kExprContNew, cont_r_r_c,
        kExprSwitch, cont_r_r_c, switch_tag,
        kExprLocalSet, 2,
        ...a_create,
        ...a_consume,
        kExprLocalGet, 2, kExprRefAsNonNull,
        kExprSuspend, suspend_tag,
      ]);

  builder.addDeclarativeElementSegment([target_fn.index, starter_fn.index]);

  const [m_create, m_consume] = makeIterOps(kNumIters, 0, 1);
  builder.addFunction('main', sig_i_s)
      .addLocals(kWasmI32, 1)
      .addLocals(wasmRefNullType(cont_r_r), 1)
      .addLocals(wasmRefNullType(struct_type), 1)
      .addBody([
        kExprBlock, sig_block,
          kExprLocalGet, 0,
          kExprRefFunc, starter_fn.index,
          kExprContNew, cont_r_s,
          kExprResume, cont_r_s, 2,
            kOnSwitch, switch_tag,
            kOnSuspend, suspend_tag, 0,
          kExprGlobalSet, g_res.index,
          kExprGlobalGet, g_res.index,
          kGCPrefix, kExprStructGet, struct_type, 0,
          kExprReturn,
        kExprEnd,
        kExprLocalSet, 2,
        kExprLocalSet, 3,
        kExprLocalGet, 3, kGCPrefix, kExprStructGet, struct_type, 0,
        ...wasmI32Const(3), kExprI32Add,
        kGCPrefix, kExprStructNew, struct_type,
        kExprLocalSet, 3,
        // Emit `string.as_iter` allocations in the same basic block before
        // `resume` (consumed after) so they share a block with arg-buffer
        // packing and `WasmFXResume`.
        ...m_create,
        kExprLocalGet, 3, kExprRefAsNonNull,
        kExprLocalGet, 2,
        kExprResume, cont_r_r, 0,
        kExprGlobalSet, g_res.index,
        ...m_consume,
        kExprGlobalGet, g_res.index, kGCPrefix, kExprStructGet, struct_type, 0,
      ])
      .exportFunc();

  const instance = builder.instantiate();
  for (let i = 0; i < 2500; i++) {
    assertEquals(15, instance.exports.main('hello'));
  }
})();

// Subtest 4: Exercise `resume_throw` and `resume_throw_ref` returning a
// young-gen struct, with `string.as_iter` allocations in the same basic block
// before `resume_throw_ref` (consumed afterward).
(function TestResumeThrowRescheduling() {
  const builder = new WasmModuleBuilder();
  const struct_type = builder.addStruct([makeField(kWasmI32, true)]);
  const ref_struct = wasmRefType(struct_type);
  const ref_str = wasmRefType(kWasmStringRef);

  const sig_r_v = builder.addType(makeSig([], [ref_struct]));
  const cont_r_v = builder.addCont(sig_r_v);
  const suspend_tag = builder.addTag(kSig_v_v);
  const throw_tag = builder.addTag(kSig_v_i);
  const sig_i_s = builder.addType(makeSig([ref_str], [kWasmI32]));
  const sig_e_v = builder.addType(makeSig([], [kWasmExnRef]));

  const g_res = builder.addGlobal(wasmRefNullType(struct_type), true, false);

  const catcher = builder.addFunction('catcher', sig_r_v).addBody([
    kExprBlock, kWasmI32,
      kExprTryTable, kWasmVoid, 1,
      kCatchNoRef, throw_tag, 0,
        kExprSuspend, suspend_tag,
      kExprEnd,
      kExprUnreachable,
    kExprEnd,
    kGCPrefix, kExprStructNew, struct_type,
  ]);
  builder.addDeclarativeElementSegment([catcher.index]);

  const make_exn = builder.addFunction('make_exn', sig_e_v).addBody([
    kExprBlock, sig_e_v,
      kExprTryTable, kWasmVoid, 1,
      kCatchAllRef, 0,
        ...wasmI32Const(42),
        kExprThrow, throw_tag,
      kExprEnd,
      kExprUnreachable,
    kExprEnd,
  ]);

  const kNumIters = 40;
  const [c_create, c_consume] = makeIterOps(kNumIters, 0, 1);
  builder.addFunction('main', sig_i_s)
      .addLocals(kWasmI32, 1)
      .addLocals(kWasmExnRef, 1)
      .addLocals(wasmRefNullType(cont_r_v), 1)
      .addBody([
        // Smoke check for `resume_throw` returning a young-gen struct.
        ...wasmI32Const(17),
        kExprBlock, kWasmRef, cont_r_v,
          kExprRefFunc, catcher.index,
          kExprContNew, cont_r_v,
          kExprResume, cont_r_v, 1, kOnSuspend, suspend_tag, 0,
          kExprUnreachable,
        kExprEnd,
        kExprResumeThrow, cont_r_v, throw_tag, 0,
        kGCPrefix, kExprStructGet, struct_type, 0,
        // Exercise `resume_throw_ref` with `string.as_iter` allocations in the
        // same basic block before `WasmFXResumeThrowRef` and consumed after.
        kExprCallFunction, make_exn.index,
        kExprLocalSet, 2,
        kExprBlock, kWasmRef, cont_r_v,
          kExprRefFunc, catcher.index,
          kExprContNew, cont_r_v,
          kExprResume, cont_r_v, 1, kOnSuspend, suspend_tag, 0,
          kExprUnreachable,
        kExprEnd,
        kExprLocalSet, 3,
        ...c_create,
        kExprLocalGet, 2,
        kExprLocalGet, 3,
        kExprResumeThrowRef, cont_r_v, 0,
        kExprGlobalSet, g_res.index,
        ...c_consume,
        kExprGlobalGet, g_res.index, kGCPrefix, kExprStructGet, struct_type, 0,
        kExprI32Add,
      ])
      .exportFunc();

  const instance = builder.instantiate();
  for (let i = 0; i < 2500; i++) {
    assertEquals(59, instance.exports.main('hello'));
  }
})();

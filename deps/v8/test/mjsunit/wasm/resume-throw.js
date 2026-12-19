// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wasmfx --expose-gc

d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

let builder = new WasmModuleBuilder();
let sig_v_v = builder.addType(kSig_v_v);
let cont_index = builder.addCont(sig_v_v);
let suspend_tag_index = builder.addTag(kSig_v_v);
let throw_tag_index = builder.addTag(kSig_v_i);
let sig_i_c = makeSig([wasmRefNullType(cont_index)], [kWasmI32]);
let sig_e_v = makeSig([], [kWasmExnRef]);
const kReturn = 12;
const kSuspend = 34;
const kThrow = 56;
const kExceptionValue = 78;
let suspend = builder.addFunction("suspend", kSig_v_v)
.addBody([
    kExprSuspend, suspend_tag_index,
]).exportFunc();
let assert_equal = builder.addFunction("assert_equal", kSig_v_ii)
.addBody([
    kExprLocalGet, 0,
    kExprLocalGet, 1,
    kExprI32Eq,
    kExprBrIf, 0,
    kExprUnreachable,
]);
let try_suspend = builder.addFunction("try_suspend", kSig_v_v)
.addBody([
    kExprBlock, kWasmI32,
      kExprTryTable, kWasmVoid, 1,
      kCatchNoRef, throw_tag_index, 0,
        kExprSuspend, suspend_tag_index,
      kExprEnd,
      kExprUnreachable,
    kExprEnd,
    kExprI32Const, kExceptionValue,
    kExprCallFunction, assert_equal.index,
]).exportFunc();
let suspend_twice = builder.addFunction("suspend_twice", kSig_v_v)
.addBody([
    kExprBlock, kWasmI32,
      kExprTryTable, kWasmVoid, 1,
      kCatchNoRef, throw_tag_index, 0,
        kExprSuspend, suspend_tag_index,
      kExprEnd,
      kExprUnreachable,
    kExprEnd,
    kExprI32Const, kExceptionValue,
    kExprCallFunction, assert_equal.index,
    kExprSuspend, suspend_tag_index,
]).exportFunc();
let resume_throw = builder.addFunction("resume_throw", sig_i_c)
    .addBody([
        kExprBlock, kWasmI32,
          kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, throw_tag_index, 0,
            kExprBlock, kWasmRef, cont_index,
              kExprI32Const, kExceptionValue,
              kExprLocalGet, 0,
              kExprResumeThrow, cont_index, throw_tag_index, 1,
              kOnSuspend, suspend_tag_index, 0,
              kExprI32Const, kReturn,
              kExprReturn,
            kExprEnd,
            kExprDrop,
            kExprI32Const, kSuspend,
            kExprReturn,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprI32Const, kExceptionValue,
        kExprCallFunction, assert_equal.index,
        kExprI32Const, kThrow,
    ]).exportFunc();
builder.addFunction("resume_throw_cont_new", kSig_i_v)
    .addBody([
        kExprRefFunc, suspend.index,
        kExprContNew, cont_index,
        kExprCallFunction, resume_throw.index,
    ]).exportFunc();
// Check that a new cont is invalidated after resume_throw.
builder.addFunction("resume_throw_cont_new_bad", kSig_i_v)
    .addLocals(wasmRefNullType(cont_index), 1)
    .addBody([
        kExprBlock, kWasmI32,
          kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, throw_tag_index, 0,
            kExprI32Const, kExceptionValue,
            kExprRefFunc, suspend.index,
            kExprContNew, cont_index,
            kExprLocalTee, 0,
            kExprResumeThrow, cont_index, throw_tag_index, 0,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprLocalGet, 0,
        kExprResume, cont_index, 0,
    ]).exportFunc();
builder.addFunction("resume_throw_suspended_uncaught", kSig_i_v)
    .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprRefFunc, suspend.index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 1, kOnSuspend, suspend_tag_index, 0,
          kExprUnreachable,
        kExprEnd,
        kExprCallFunction, resume_throw.index,
    ]).exportFunc();
builder.addFunction("resume_throw_suspended_caught", kSig_i_v)
    .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprRefFunc, try_suspend.index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 1, kOnSuspend, suspend_tag_index, 0,
          kExprUnreachable,
        kExprEnd,
        kExprCallFunction, resume_throw.index,
    ]).exportFunc();
builder.addFunction("resume_throw_resuspend", kSig_i_v)
    .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprRefFunc, suspend_twice.index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 1, kOnSuspend, suspend_tag_index, 0,
          kExprUnreachable,
        kExprEnd,
        kExprCallFunction, resume_throw.index,
    ]).exportFunc();

let get_exnref = builder.addFunction("get_exnref", sig_e_v)
    .addBody([
      kExprBlock, kExnRefCode,
        kExprTryTable, kWasmVoid, 1,
        kCatchAllRef, 0,
          kExprI32Const, kExceptionValue,
          kExprThrow, throw_tag_index,
        kExprEnd,
        kExprUnreachable,
      kExprEnd,
    ]);
let resume_throw_ref = builder.addFunction("resume_throw_ref", sig_i_c)
    .addBody([
        kExprBlock, kWasmI32,
          kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, throw_tag_index, 0,
            kExprBlock, kWasmRef, cont_index,
              kExprCallFunction, get_exnref.index,
              kExprLocalGet, 0,
              kExprResumeThrowRef, cont_index, 1,
              kOnSuspend, suspend_tag_index, 0,
              kExprI32Const, kReturn,
              kExprReturn,
            kExprEnd,
            kExprDrop,
            kExprI32Const, kSuspend,
            kExprReturn,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprI32Const, kExceptionValue,
        kExprCallFunction, assert_equal.index,
        kExprI32Const, kThrow,
    ]).exportFunc();
builder.addFunction("resume_throw_ref_cont_new", kSig_i_v)
    .addBody([
        kExprRefFunc, suspend.index,
        kExprContNew, cont_index,
        kExprCallFunction, resume_throw_ref.index,
    ]).exportFunc();
builder.addFunction("resume_throw_ref_cont_new_bad", kSig_i_v)
    .addLocals(wasmRefNullType(cont_index), 1)
    .addBody([
        kExprBlock, kWasmI32,
          kExprTryTable, kWasmVoid, 1,
          kCatchNoRef, throw_tag_index, 0,
            kExprCallFunction, get_exnref.index,
            kExprRefFunc, suspend.index,
            kExprContNew, cont_index,
            kExprLocalTee, 0,
            kExprResumeThrowRef, cont_index, 0,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprLocalGet, 0,
        kExprResume, cont_index, 0,
    ]).exportFunc();
builder.addFunction("resume_throw_ref_suspended_uncaught", kSig_i_v)
    .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprRefFunc, suspend.index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 1, kOnSuspend, suspend_tag_index, 0,
          kExprUnreachable,
        kExprEnd,
        kExprCallFunction, resume_throw_ref.index,
    ]).exportFunc();
builder.addFunction("resume_throw_ref_suspended_caught", kSig_i_v)
    .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprRefFunc, try_suspend.index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 1, kOnSuspend, suspend_tag_index, 0,
          kExprUnreachable,
        kExprEnd,
        kExprCallFunction, resume_throw_ref.index,
    ]).exportFunc();
builder.addFunction("resume_throw_ref_resuspend", kSig_i_v)
    .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprRefFunc, suspend_twice.index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 1, kOnSuspend, suspend_tag_index, 0,
          kExprUnreachable,
        kExprEnd,
        kExprCallFunction, resume_throw_ref.index,
    ]).exportFunc();

(function TestResumeThrow() {
  print(arguments.callee.name);
  let instance = builder.instantiate();
  assertEquals(kThrow, instance.exports.resume_throw_cont_new());
  assertThrows(instance.exports.resume_throw_cont_new_bad,
      WebAssembly.RuntimeError, /resuming an invalid continuation/);
  assertEquals(kThrow, instance.exports.resume_throw_suspended_uncaught());
  assertEquals(kReturn, instance.exports.resume_throw_suspended_caught());
  assertEquals(kSuspend, instance.exports.resume_throw_resuspend());
})();

(function TestResumeThrowRef() {
  print(arguments.callee.name);
  let instance = builder.instantiate();
  assertEquals(kThrow, instance.exports.resume_throw_ref_cont_new());
  assertThrows(instance.exports.resume_throw_ref_cont_new_bad,
      WebAssembly.RuntimeError, /resuming an invalid continuation/);
  assertEquals(kThrow, instance.exports.resume_throw_ref_suspended_uncaught());
  assertEquals(kReturn, instance.exports.resume_throw_ref_suspended_caught());
  assertEquals(kSuspend, instance.exports.resume_throw_ref_resuspend());
})();

// Verify that 0-handler resume_throw and resume_throw_ref on a suspended
// continuation store nullptr in StackMemory::effect_handlers_ and are skipped
// cleanly when the resumed stack catches the exception and resuspends to an
// outer handler.
(function TestZeroHandlerResumeThrowOnSuspendedStack() {
  print(arguments.callee.name);
  let b = new WasmModuleBuilder();
  let sig_v_v = b.addType(kSig_v_v);
  let cont_idx = b.addCont(sig_v_v);
  let suspend_tag = b.addTag(kSig_v_v);
  let throw_tag = b.addTag(kSig_v_i);

  let inner = b.addFunction('inner', sig_v_v)
      .addBody([
        kExprBlock, kWasmI32,
          kExprTryTable, kWasmVoid, 1, kCatchNoRef, throw_tag, 0,
            kExprSuspend, suspend_tag,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprI32Const, kExceptionValue,
        kExprI32Ne,
        kExprIf, kWasmVoid, kExprUnreachable, kExprEnd,
        kExprSuspend, suspend_tag,
      ]);

  let get_exn = b.addFunction('get_exn', makeSig([], [kWasmExnRef]))
      .addBody([
        kExprBlock, kExnRefCode,
          kExprTryTable, kWasmVoid, 1, kCatchAllRef, 0,
            kExprI32Const, kExceptionValue,
            kExprThrow, throw_tag,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
      ]);

  function addMiddle(name, resume_throw_body) {
    return b.addFunction(name, sig_v_v)
        .addLocals(wasmRefNullType(cont_idx), 1)
        .addBody([
          kExprBlock, kWasmRef, cont_idx,
            kExprRefFunc, inner.index,
            kExprContNew, cont_idx,
            kExprResume, cont_idx, 1, kOnSuspend, suspend_tag, 0,
            kExprUnreachable,
          kExprEnd,
          kExprLocalSet, 0,
          ...resume_throw_body,
        ]);
  }
  let mid_throw = addMiddle('mid_throw', [
    kExprI32Const, kExceptionValue,
    kExprLocalGet, 0,
    kExprResumeThrow, cont_idx, throw_tag, 0,
  ]);
  let mid_throw_ref = addMiddle('mid_throw_ref', [
    kExprCallFunction, get_exn.index,
    kExprLocalGet, 0,
    kExprResumeThrowRef, cont_idx, 0,
  ]);
  b.addDeclarativeElementSegment(
      [inner.index, mid_throw.index, mid_throw_ref.index]);

  function addDriver(name, mid_fn) {
    b.addFunction(name, kSig_i_v)
        .addBody([
          kExprBlock, kWasmRef, cont_idx,
            kExprRefFunc, mid_fn.index,
            kExprContNew, cont_idx,
            kExprResume, cont_idx, 1, kOnSuspend, suspend_tag, 0,
            kExprI32Const, 0,
            kExprReturn,
          kExprEnd,
          kExprResume, cont_idx, 0,
          kExprI32Const, 42,
        ])
        .exportFunc();
  }
  addDriver('run_throw', mid_throw);
  addDriver('run_throw_ref', mid_throw_ref);

  let inst = b.instantiate();
  assertEquals(42, inst.exports.run_throw());
  assertEquals(42, inst.exports.run_throw_ref());
})();

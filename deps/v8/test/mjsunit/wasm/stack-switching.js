// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wasmfx --expose-gc

d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

let builder = new WasmModuleBuilder();
let sig_v_v = builder.addType(kSig_v_v);
let cont_index = builder.addCont(sig_v_v);
let gc_index = builder.addImport("m", "gc", kSig_v_v);
builder.addExport("gc", gc_index);
let jspi_suspending_index = builder.addImport("m", "jspi_suspending", sig_v_v);
builder.addExport("jspi_suspending", jspi_suspending_index);
let call_next_from_js_index =
    builder.addImport("m", "call_next_from_js", kSig_v_v);
builder.addExport("call_next_from_js", call_next_from_js_index);
let get_next_sig = builder.addType(makeSig([], [wasmRefNullType(sig_v_v)]));
let get_next_index = builder.addImport("m", "get_next", get_next_sig);
let tag0_index = builder.addTag(kSig_v_v);
let tag1_index = builder.addTag(kSig_v_v);
// A list of wasm functions where each function is expected to pop and call
// the next one in the list, to easily create specific call stacks.
let call_stack = builder.addGlobal(kWasmAnyRef, true).exportAs("call_stack");
let rejecting_promise_index = builder.addImport(
    "m", "rejecting_promise", sig_v_v);
builder.addExport("rejecting_promise", rejecting_promise_index);
let g_cont = builder.addGlobal(wasmRefNullType(cont_index), true, false);
builder.addFunction("cont_new_null", kSig_v_v)
    .addBody([
        kExprRefNull, kNullFuncRefCode,
        kExprContNew, cont_index,
        kExprUnreachable,
    ]).exportFunc();
builder.addFunction("resume_null", kSig_v_v)
    .addBody([
        kExprRefNull, kNullContRefCode,
        kExprResume, cont_index,
        kExprUnreachable,
    ]).exportFunc();
builder.addFunction("throw_error", kSig_v_v)
    .addBody([kExprThrow, tag0_index]).exportFunc();
builder.addFunction("call_next_as_cont", kSig_v_v)
    .addBody([
        kExprCallFunction, get_next_index,
        kExprContNew, cont_index,
        kExprResume, cont_index, 0,
    ]).exportFunc();
builder.addFunction("call_next", kSig_v_v)
    .addBody([
        kExprCallFunction, get_next_index,
        kExprCallRef, sig_v_v,
    ]).exportFunc();
builder.addFunction("suspend_jspi_twice", kSig_v_v)
    .addBody([
        kExprCallFunction, jspi_suspending_index,
        kExprCallFunction, jspi_suspending_index,
    ]).exportFunc();
builder.addFunction("call_next_in_catch_all", kSig_v_v)
    .addBody([
      kExprTryTable, kWasmVoid, 1,
      kCatchAllNoRef, 0,
        kExprCallFunction, get_next_index,
        kExprCallRef, sig_v_v,
      kExprEnd,
    ]).exportFunc();
let nop_index = builder.addFunction("nop", kSig_v_v).addBody([]).exportFunc().index;
builder.addFunction("resume_next_handle_tag0", kSig_v_v)
    .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprCallFunction, get_next_index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 1, kOnSuspend, tag0_index, 0,
          kExprUnreachable,
        kExprEnd,
        kExprDrop,
    ]).exportFunc();
builder.addFunction("resume_next_handle_tag1", kSig_v_v)
    .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprCallFunction, get_next_index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 1, kOnSuspend, tag1_index, 0,
          kExprUnreachable,
        kExprEnd,
        kExprDrop,
        kExprUnreachable,
    ]).exportFunc();
builder.addFunction("resume_next_handle_switch0", kSig_v_v)
    .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprCallFunction, get_next_index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 2,
            kOnSuspend, tag0_index, 0,
            kOnSwitch, tag0_index,
          kExprUnreachable,
        kExprEnd,
        kExprDrop,
    ]).exportFunc();
builder.addFunction("resume_next_twice", kSig_v_v)
    .addBody([
        kExprBlock, kWasmRef, cont_index,
          kExprCallFunction, get_next_index,
          kExprContNew, cont_index,
          kExprResume, cont_index, 1, kOnSuspend, tag0_index, 0,
          kExprUnreachable,
        kExprEnd,
        kExprResume, cont_index, 0,
    ]).exportFunc();
builder.addFunction("resume_next_with_handler_and_catch_all", kSig_i_v)
    .addBody([
        kExprBlock, kWasmVoid,
          kExprTryTable, kWasmVoid, 1,
          kCatchAllNoRef, 0,
            kExprBlock, kWasmRef, cont_index,
              kExprCallFunction, get_next_index,
              kExprContNew, cont_index,
              kExprResume, cont_index, 1, kOnSuspend, tag0_index, 0,
              kExprI32Const, 10,
              kExprReturn,
            kExprEnd,
            kExprDrop,
            kExprI32Const, 11,
            kExprReturn,
          kExprEnd,
          kExprUnreachable,
        kExprEnd,
        kExprI32Const, 12,
        kExprReturn,
    ]).exportFunc();
builder.addFunction("throw_exn", kSig_v_v)
    .addBody([
        kExprThrow, tag0_index
    ]).exportFunc();
let suspend_tag0 = builder.addFunction("suspend_tag0", kSig_v_v)
    .addBody([
        kExprSuspend, tag0_index
    ]).exportFunc();
builder.addFunction("suspend_tag1", kSig_v_v)
    .addBody([
        kExprSuspend, tag1_index
    ]).exportFunc();
builder.addFunction("resume_bad_cont_1", kSig_v_v)
    .addBody([
          kExprRefFunc, nop_index,
          kExprContNew, cont_index,
          kExprGlobalSet, g_cont.index,
          kExprGlobalGet, g_cont.index,
          kExprResume, cont_index, 0,
          // Reusing cont after return.
          kExprGlobalGet, g_cont.index,
          kExprResume, cont_index, 0
    ]).exportFunc();
builder.addFunction("resume_bad_cont_2", kSig_v_v)
    .addBody([
          kExprBlock, kWasmRef, cont_index,
            kExprRefFunc, suspend_tag0.index,
            kExprContNew, cont_index,
            kExprGlobalSet, g_cont.index,
            kExprGlobalGet, g_cont.index,
            kExprResume, cont_index, 1, kOnSuspend, tag0_index, 0,
            kExprReturn,
          kExprEnd,
          kExprDrop,
          // Reusing cont after suspend.
          kExprGlobalGet, g_cont.index,
          kExprResume, cont_index, 0
    ]).exportFunc();
let helper = builder.addFunction("resume_bad_cont_3_helper", kSig_v_v)
    .addBody([
        kExprGlobalGet, g_cont.index,
        // Reusing cont before return/suspend.
        kExprResume, cont_index, 0,
    ]).exportFunc();
builder.addFunction("resume_bad_cont_3", kSig_v_v)
    .addLocals(wasmRefNullType(cont_index), 1)
    .addBody([
          kExprRefFunc, helper.index,
          kExprContNew, cont_index,
          kExprGlobalSet, g_cont.index,
          kExprGlobalGet, g_cont.index,
          kExprResume, cont_index, 0
    ]).exportFunc();
builder.addFunction("resume_next_with_two_handlers", kSig_i_v)
    .addBody([
        kExprBlock, kWasmVoid,
          kExprBlock, kWasmRef, cont_index,
            kExprBlock, kWasmRef, cont_index,
              kExprCallFunction, get_next_index,
              kExprContNew, cont_index,
              kExprResume, cont_index, 2,
                kOnSuspend, tag0_index, 0,
                kOnSuspend, tag1_index, 1,
              kExprUnreachable,
            kExprEnd,
            kExprDrop,
            kExprI32Const, 0,
            kExprReturn,
          kExprEnd,
          kExprDrop,
          kExprI32Const, 1,
          kExprReturn,
        kExprEnd,
        kExprUnreachable,
    ]).exportFunc();
builder.addFunction("resume_next_with_two_handlers_same_tag", kSig_i_v)
    .addBody([
        kExprBlock, kWasmVoid,
          kExprBlock, kWasmRef, cont_index,
            kExprBlock, kWasmRef, cont_index,
              kExprCallFunction, get_next_index,
              kExprContNew, cont_index,
              kExprResume, cont_index, 2,
                kOnSuspend, tag0_index, 0,
                kOnSuspend, tag0_index, 1,
              kExprUnreachable,
            kExprEnd,
            kExprDrop,
            kExprI32Const, 0,
            kExprReturn,
          kExprEnd,
          kExprDrop,
          kExprI32Const, 1,
          kExprReturn,
        kExprEnd,
        kExprUnreachable,
    ]).exportFunc();
let loop_sig = builder.addType(makeSig([wasmRefNullType(cont_index)], [wasmRefNullType(cont_index)]));
builder.addFunction("handler_is_loop", kSig_i_v)
    .addLocals(kWasmI32, 1)
    .addBody([
        kExprRefFunc, suspend_tag0.index,
        kExprContNew, cont_index,
        kExprLoop, loop_sig,
          // The suspension is handled by the loop, so this should be
          // executed twice:
          kExprLocalGet, 0,
          kExprI32Const, 1,
          kExprI32Add,
          kExprLocalSet, 0,
          kExprResume, cont_index, 1,
            kOnSuspend, tag0_index, 0,
          // The second time, the continuation returns normally.
          kExprLocalGet, 0,
          kExprReturn,
        kExprEnd,
        kExprUnreachable,
    ]).exportFunc();
let instance;
instance = builder.instantiate( {m: {
  gc,
  jspi_suspending: new WebAssembly.Suspending(() => {}),
  call_next_from_js: () => instance.exports.call_stack.value.shift()(),
  get_next: () => instance.exports.call_stack.value.shift(),
  rejecting_promise: new WebAssembly.Suspending(() => Promise.reject())
}});

(function TestNullRefs() {
  print(arguments.callee.name);
  assertThrows(instance.exports.cont_new_null, WebAssembly.RuntimeError);
  assertThrows(instance.exports.resume_null, WebAssembly.RuntimeError);
})();

(function TestInitialResumeAndReturn() {
  print(arguments.callee.name);
  instance.exports.call_stack.value = [
      instance.exports.call_next_as_cont,
      instance.exports.gc
  ];
  instance.exports.call_next();

  instance.exports.call_stack.value = [
      instance.exports.call_next_as_cont,
      instance.exports.call_next_as_cont,
      instance.exports.call_next_as_cont,
      instance.exports.gc,
  ];
  instance.exports.call_next();

  instance.exports.call_stack.value = [
      instance.exports.call_next_as_cont,
      instance.exports.call_next_as_cont,
      instance.exports.call_next_as_cont,
      instance.exports.throw_error,
  ];
  assertThrows(instance.exports.call_next, WebAssembly.Exception);
})();

(function TestWasmFXResumeAndJSPISuspend() {
  print(arguments.callee.name);
  // Suspend multiple WasmFX stacks with JSPI.
  instance.exports.call_stack.value = [
      instance.exports.call_next_as_cont,
      instance.exports.jspi_suspending
  ];
  WebAssembly.promising(instance.exports.call_next)();

  // Throw if the top WasmFX stack contains JS frames:
  instance.exports.call_stack.value = [
      instance.exports.call_next_as_cont,
      instance.exports.call_next_from_js,
      instance.exports.jspi_suspending
  ];
  assertThrowsAsync(
      WebAssembly.promising(instance.exports.call_next_as_cont)(),
      WebAssembly.SuspendError);

  // Throw if an intermediate stack contains JS frames.
  instance.exports.call_stack.value = [
      instance.exports.call_next_as_cont,
      instance.exports.call_next_from_js,
      instance.exports.call_next_as_cont,
      instance.exports.jspi_suspending
  ];
  assertThrowsAsync(
      WebAssembly.promising(instance.exports.call_next_as_cont)(),
      WebAssembly.SuspendError);

  // Catch error in an intermediate stack.
  instance.exports.call_stack.value = [
      instance.exports.call_next_in_catch_all,
      instance.exports.call_next_as_cont,
      instance.exports.rejecting_promise,
  ];
  WebAssembly.promising(instance.exports.call_next_as_cont)()
})();

(function TestSuspend() {
  print(arguments.callee.name);

  instance.exports.call_stack.value = [
      instance.exports.suspend_tag0
  ];
  instance.exports.resume_next_twice();

  // A resume instruction within a try scope triggers interesting code paths:
  // the resume builtin call must be able to handle either exceptions or
  // effects.
  // Test the three possible successors of the resume instruction: normal
  // return, exception handler and effect handler.
  instance.exports.call_stack.value = [
      instance.exports.nop
  ];
  assertEquals(10, instance.exports.resume_next_with_handler_and_catch_all());

  instance.exports.call_stack.value = [
      instance.exports.suspend_tag0
  ];
  assertEquals(11, instance.exports.resume_next_with_handler_and_catch_all());

  instance.exports.call_stack.value = [
      instance.exports.throw_exn
  ];
  assertEquals(12, instance.exports.resume_next_with_handler_and_catch_all());

  instance.exports.call_stack.value = [
      instance.exports.call_next_as_cont,
      instance.exports.call_next_as_cont,
      instance.exports.suspend_tag0,
  ];
  instance.exports.resume_next_twice();

  instance.exports.call_stack.value = [
      instance.exports.resume_next_handle_tag1,
      instance.exports.suspend_tag0
  ];
  instance.exports.resume_next_handle_tag0();
})();

(function TestSwitch() {
  print(arguments.callee.name);

  // Check unaffected by switch tag
  instance.exports.call_stack.value = [
      instance.exports.resume_next_handle_tag1,
      instance.exports.suspend_tag0
  ];
  instance.exports.resume_next_handle_switch0();
})();

(function TestSuspendError() {
  print(arguments.callee.name);
  // Throw if the top WasmFX stack contains JS frames:
  instance.exports.call_stack.value = [
      instance.exports.call_next_as_cont,
      instance.exports.call_next_from_js,
      instance.exports.suspend_tag0,
  ];
  assertThrows(instance.exports.resume_next_handle_tag0,
      WebAssembly.RuntimeError, /WasmFX: unhandled suspend/);

  // Throw if an intermediate stack contains JS frames.
  instance.exports.call_stack.value = [
      instance.exports.call_next_as_cont,
      instance.exports.call_next_from_js,
      instance.exports.call_next_as_cont,
      instance.exports.suspend_tag0,
  ];
  assertThrows(instance.exports.resume_next_handle_tag0,
      WebAssembly.RuntimeError, /WasmFX: unhandled suspend/);

  instance.exports.call_stack.value = [
      instance.exports.suspend_tag1];
  assertThrows(instance.exports.resume_next_handle_tag0,
      WebAssembly.RuntimeError, /WasmFX: unhandled suspend/);
})();

(function TestInvalidContinuation() {
  print(arguments.callee.name);
  assertThrows(instance.exports.resume_bad_cont_1, WebAssembly.RuntimeError);
  assertThrows(instance.exports.resume_bad_cont_2, WebAssembly.RuntimeError);
  assertThrows(instance.exports.resume_bad_cont_3, WebAssembly.RuntimeError);
})();

(function TestMultipleHandlers() {
  print(arguments.callee.name);
  instance.exports.call_stack.value = [instance.exports.suspend_tag0];
  assertEquals(0, instance.exports.resume_next_with_two_handlers());
  instance.exports.call_stack.value = [instance.exports.suspend_tag1];
  assertEquals(1, instance.exports.resume_next_with_two_handlers());

  // If the same tag is used multiple times, use the first occurrence.
  instance.exports.call_stack.value = [instance.exports.suspend_tag0];
  assertEquals(0, instance.exports.resume_next_with_two_handlers_same_tag());
})();

(function TestLoopHandler() {
  print(arguments.callee.name);
  assertEquals(2, instance.exports.handler_is_loop());
})();

(function TestJSPIAndWasmFXSuspendError() {
  print(arguments.callee.name);
  assertThrowsAsync(
      WebAssembly.promising(instance.exports.suspend_tag0)(),
      WebAssembly.RuntimeError);

  instance.exports.call_stack.value = [instance.exports.suspend_tag0];
  assertThrowsAsync(
      WebAssembly.promising(instance.exports.call_next_as_cont)(),
      WebAssembly.RuntimeError);
})();

(function TestJSPIInWasmFXSuspendTwice() {
  print(arguments.callee.name);
  let promise;
  let call_promising = () => {
    promise = WebAssembly.promising(instance.exports.suspend_jspi_twice)();
  };
  instance.exports.call_stack.value = [
      instance.exports.call_next_from_js,
      call_promising,
  ];
  instance.exports.call_next_as_cont();
  assertPromiseResult(promise);
})();

// Verify that handled resume sites preserve distinct source positions even
// though InstructionSelector emits a leading kArchNop for the slice constant.
(function TestHandledResumeSourcePositions() {
  print(arguments.callee.name);
  let b = new WasmModuleBuilder();
  let sig_v_v = b.addType(kSig_v_v);
  let cont_idx = b.addCont(sig_v_v);
  let tag = b.addTag(kSig_v_v);
  let trap =
      b.addFunction('trap', sig_v_v).addBody([kExprUnreachable]).exportFunc();
  let resume_branch = [
    kExprBlock, kWasmRef, cont_idx,
      kExprLocalGet, 1,
      kExprResume, cont_idx, 1, kOnSuspend, tag, 0,
      kExprReturn,
    kExprEnd,
    kExprDrop,
  ];
  b.addFunction('run', kSig_v_i)
      .addLocals(wasmRefNullType(cont_idx), 1)
      .addBody([
        kExprRefFunc, trap.index,
        kExprContNew, cont_idx,
        kExprLocalSet, 1,
        kExprLocalGet, 0,
        kExprIf, kWasmVoid, ...resume_branch,
        kExprElse, ...resume_branch,
        kExprEnd,
      ])
      .exportFunc();

  let instance = b.instantiate();
  let prev = Error.prepareStackTrace;
  Error.prepareStackTrace = (error, frames) => frames;
  try {
    function getCallerPos(branch) {
      try {
        instance.exports.run(branch);
        assertUnreachable();
      } catch (e) {
        assertInstanceof(e, WebAssembly.RuntimeError);
        assertEquals('trap', e.stack[0].getFunctionName());
        assertEquals('run', e.stack[1].getFunctionName());
        return e.stack[1].getPosition();
      }
    }
    let pos0 = getCallerPos(0);
    let pos1 = getCallerPos(1);
    assertNotEquals(pos0, pos1);
    assertTrue(pos0 > pos1);
  } finally {
    Error.prepareStackTrace = prev;
  }
})();

(function TestAliasedTagHandlerOrder() {
  print(arguments.callee.name);
  let alias_builder = new WasmModuleBuilder();
  let sig_v_v = alias_builder.addType(kSig_v_v);
  let cont_v = alias_builder.addCont(sig_v_v);
  let sig_v_c = alias_builder.addType(makeSig([wasmRefType(cont_v)], []));
  let cont_c = alias_builder.addCont(sig_v_c);
  // Import the same JS tag under two distinct tag indices, plus two defined
  // tags (defined tags never alias and are scanned past inline on fast path).
  let t0 = alias_builder.addImportedTag("m", "t", kSig_v_v);
  let t1 = alias_builder.addImportedTag("m", "t", kSig_v_v);
  let d2 = alias_builder.addTag(kSig_v_v);
  let d3 = alias_builder.addTag(kSig_v_v);
  let blk = alias_builder.addType(makeSig([], [wasmRefType(cont_v)]));

  let suspenders = {};
  for (let [name, tag] of [["s0", t0], ["s1", t1], ["s2", d2], ["s3", d3]]) {
    suspenders[name] = alias_builder.addFunction(name, sig_v_v)
        .addBody([kExprSuspend, tag]).exportFunc();
    alias_builder.addDeclarativeElementSegment([suspenders[name].index]);
  }
  let nop_target = alias_builder.addFunction("nop_target", sig_v_c)
      .addBody([]);
  let switch_t0 = alias_builder.addFunction("switch_t0", sig_v_v)
      .addBody([
        kExprRefFunc, nop_target.index,
        kExprContNew, cont_c,
        kExprSwitch, cont_c, t0,
      ]);
  alias_builder.addDeclarativeElementSegment(
      [nop_target.index, switch_t0.index]);

  // Returns 1 if the first handler ran, 2 if the second ran, 0 on return.
  function addCase(name, suspender, first, second) {
    alias_builder.addFunction(name, kSig_i_v).addBody([
      kExprBlock, blk,
        kExprBlock, blk,
          kExprRefFunc, suspender.index,
          kExprContNew, cont_v,
          kExprResume, cont_v, 2, kOnSuspend, first, 0, kOnSuspend, second, 1,
          kExprI32Const, 0, kExprReturn,
        kExprEnd,
        kExprDrop, kExprI32Const, 1, kExprReturn,
      kExprEnd,
      kExprDrop, kExprI32Const, 2,
    ]).exportFunc();
  }

  // First handler aliases the suspended tag under another index: first wins.
  addCase("t0_on_t1_t0", suspenders.s0, t1, t0);
  addCase("t1_on_t0_t1", suspenders.s1, t0, t1);
  // Same index first (fast path).
  addCase("t0_on_t0_t1", suspenders.s0, t0, t1);
  addCase("t1_on_t1_t0", suspenders.s1, t1, t0);
  // Non-aliasing defined tag first: skipped on fast path, second handler runs.
  addCase("t0_on_d2_t0", suspenders.s0, d2, t0);
  addCase("t1_on_d2_t0", suspenders.s1, d2, t0);
  addCase("d3_on_d2_d3", suspenders.s3, d2, d3);
  // Defined tag paired with imported tag (fast path bails at imported t0; slow
  // path rejects t0 via tags_table, then direct hit on d2).
  addCase("d2_on_t0_d2", suspenders.s2, t0, d2);
  addCase("d2_on_d2_t0", suspenders.s2, d2, t0);

  // Preceding switch handler for an aliased or defined tag (including the same
  // tag index) must not block a suspend handler.
  alias_builder.addFunction("t0_on_switch_t1_suspend_t0", kSig_i_v).addBody([
    kExprBlock, blk,
      kExprRefFunc, suspenders.s0.index,
      kExprContNew, cont_v,
      kExprResume, cont_v, 2, kOnSwitch, t1, kOnSuspend, t0, 0,
      kExprI32Const, 0, kExprReturn,
    kExprEnd,
    kExprDrop, kExprI32Const, 1,
  ]).exportFunc();
  alias_builder.addFunction("d2_on_switch_d2_suspend_d2", kSig_i_v).addBody([
    kExprBlock, blk,
      kExprRefFunc, suspenders.s2.index,
      kExprContNew, cont_v,
      kExprResume, cont_v, 2, kOnSwitch, d2, kOnSuspend, d2, 0,
      kExprI32Const, 0, kExprReturn,
    kExprEnd,
    kExprDrop, kExprI32Const, 1,
  ]).exportFunc();

  // Switch on t0 handled by aliased imported tag t1 (slow-path canonical
  // tag-signature SBXCHECK_EQ on kOnSwitch), and switch on t0 after a
  // preceding suspend handler (both imported and defined, exercising fast-path
  // skipping of a different kind).
  alias_builder.addFunction("switch_t0_on_t1", kSig_i_v).addBody([
    kExprRefFunc, switch_t0.index,
    kExprContNew, cont_v,
    kExprResume, cont_v, 1, kOnSwitch, t1,
    kExprI32Const, 1,
  ]).exportFunc();
  alias_builder.addFunction("switch_t0_on_suspend_t1_switch_t0", kSig_i_v)
      .addBody([
        kExprBlock, blk,
          kExprRefFunc, switch_t0.index,
          kExprContNew, cont_v,
          kExprResume, cont_v, 2, kOnSuspend, t1, 0, kOnSwitch, t0,
          kExprI32Const, 1, kExprReturn,
        kExprEnd,
        kExprDrop, kExprI32Const, 2,
      ]).exportFunc();
  alias_builder.addFunction("switch_t0_on_suspend_d2_switch_t0", kSig_i_v)
      .addBody([
        kExprBlock, blk,
          kExprRefFunc, switch_t0.index,
          kExprContNew, cont_v,
          kExprResume, cont_v, 2, kOnSuspend, d2, 0, kOnSwitch, t0,
          kExprI32Const, 1, kExprReturn,
        kExprEnd,
        kExprDrop, kExprI32Const, 2,
      ]).exportFunc();

  // Cross-instance helper: resumes an arbitrary funcref under handler {tag}.
  alias_builder.addExportOfKind("d2", kExternalTag, d2);
  let sig_i_f =
      alias_builder.addType(makeSig([wasmRefType(sig_v_v)], [kWasmI32]));
  for (let [name, tag] of [["resume_on_d2", d2], ["resume_on_t1", t1]]) {
    alias_builder.addFunction(name, sig_i_f).addBody([
      kExprBlock, blk,
        kExprLocalGet, 0,
        kExprContNew, cont_v,
        kExprResume, cont_v, 1, kOnSuspend, tag, 0,
        kExprI32Const, 0, kExprReturn,
      kExprEnd,
      kExprDrop, kExprI32Const, 1,
    ]).exportFunc();
  }

  let tag = new WebAssembly.Tag({parameters: []});
  let alias_module = alias_builder.toModule();
  let inst1 = new WebAssembly.Instance(alias_module, {m: {t: tag}});
  let inst2 = new WebAssembly.Instance(alias_module, {m: {t: tag}});
  let inst3 =
      new WebAssembly.Instance(alias_module, {m: {t: inst1.exports.d2}});
  let e = inst1.exports;
  assertEquals(1, e.t0_on_t1_t0());
  assertEquals(1, e.t1_on_t0_t1());
  assertEquals(1, e.t0_on_t0_t1());
  assertEquals(1, e.t1_on_t1_t0());
  assertEquals(2, e.t0_on_d2_t0());
  assertEquals(2, e.t1_on_d2_t0());
  assertEquals(2, e.d2_on_t0_d2());
  assertEquals(1, e.d2_on_d2_t0());
  assertEquals(2, e.d3_on_d2_d3());
  assertEquals(1, e.t0_on_switch_t1_suspend_t0());
  assertEquals(1, e.d2_on_switch_d2_suspend_d2());
  assertEquals(1, e.switch_t0_on_t1());
  assertEquals(1, e.switch_t0_on_suspend_t1_switch_t0());
  assertEquals(1, e.switch_t0_on_suspend_d2_switch_t0());

  // Cross-instance isolation and matching: same module & same tag index d2 in
  // inst2 must NOT match inst1's d2 handler, whereas shared imported tags
  // (t0/t1) and a module-defined tag (d2) exported to inst3 MUST match.
  assertEquals(1, e.resume_on_d2(inst1.exports.s2));
  assertThrows(
      () => e.resume_on_d2(inst2.exports.s2), WebAssembly.RuntimeError,
      /WasmFX: unhandled suspend/);
  assertEquals(1, e.resume_on_t1(inst2.exports.s0));
  assertEquals(1, e.resume_on_d2(inst3.exports.s0));
})();

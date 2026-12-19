// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-wasmfx --expose-gc

d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

let builder = new WasmModuleBuilder();
let sig_v_v = builder.addType(kSig_v_v);
let cont_v_v = builder.addCont(sig_v_v);
// Target of switch must take a continuation as its last parameter.
let sig_v_c = builder.addType(makeSig([wasmRefType(cont_v_v)], []));
let cont_v_c = builder.addCont(sig_v_c);
let tag0_index = builder.addTag(kSig_v_v);

let nop = builder.addFunction("nop", sig_v_c)
    .addBody([]).exportFunc();

let switch_tag0 = builder.addFunction("switch_tag0", kSig_v_v)
    .addBody([
        kExprRefFunc, nop.index,
        kExprContNew, cont_v_c,
        kExprSwitch, cont_v_c, tag0_index
    ]).exportFunc();

builder.addFunction("resume_switch", kSig_v_v)
    .addBody([
        kExprBlock, kWasmRef, cont_v_v,
          kExprRefFunc, switch_tag0.index,
          kExprContNew, cont_v_v,
          kExprResume, cont_v_v, 1,
            kOnSwitch, tag0_index,
          kExprReturn,
        kExprEnd,
        kExprDrop,
    ]).exportFunc();

builder.addFunction("resume_suspend_handle_switch", kSig_v_v)
    .addBody([
        kExprBlock, kWasmRef, cont_v_v,
          kExprRefFunc, switch_tag0.index,
          kExprContNew, cont_v_v,
          kExprResume, cont_v_v, 1,
            kOnSuspend, tag0_index, 0,
          kExprUnreachable,
        kExprEnd,
        kExprDrop,
    ]).exportFunc();

let instance = builder.instantiate();

(function TestSwitchSuccess() {
  print(arguments.callee.name);
  instance.exports.resume_switch();
})();

(function TestSwitchNoHandler() {
  print(arguments.callee.name);
  // resume_suspend_handle_switch only has an on_suspend handler.
  // The switch instruction should not be caught by it.
  assertThrows(() => instance.exports.resume_suspend_handle_switch(),
               WebAssembly.RuntimeError, /WasmFX: unhandled suspend/);
})();

(function TestSwitchArgs() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let types = [kWasmI32, kWasmI64, kWasmF32, kWasmF64, kWasmEqRef];

  builder.startRecGroup();
  let sig_switch_func = builder.addType(kSig_i_v);
  let cont_switch_func = builder.addCont(sig_switch_func);

  // return continuation signature: takes i32 and dummy continuation, returns i32
  let sig_return_cont = builder.addType(makeSig([kWasmI32, wasmRefNullType(builder.nextTypeIndex() + 1)], [kWasmI32]));
  let cont_return = builder.addCont(sig_return_cont);

  // target continuation signature: takes types + return continuation, returns i32
  let sig_target = builder.addType(makeSig(types.concat([wasmRefNullType(cont_return)]), [kWasmI32]));
  let cont_target = builder.addCont(sig_target);
  builder.endRecGroup();

  let tag_to_target = builder.addTag(makeSig([], [kWasmI32]));
  let tag_to_switch_func = builder.addTag(makeSig([], [kWasmI32]));

  let g_ref = builder.addGlobal(kWasmEqRef, true).exportAs('g_ref');

  let target = builder.addFunction("target", sig_target)
      .addBody([
          kExprLocalGet, 0, ...wasmI32Const(10), kExprI32Eq,
          kExprLocalGet, 1, ...wasmI64Const(20n), kExprI64Eq, kExprI32And,
          kExprLocalGet, 2, ...wasmF32Const(3.0), kExprF32Eq, kExprI32And,
          kExprLocalGet, 3, ...wasmF64Const(4.0), kExprF64Eq, kExprI32And,
          kExprLocalGet, 4, kExprGlobalGet, g_ref.index, kExprRefEq, kExprI32And,
          kExprIf, kWasmVoid,
          kExprElse,
            kExprUnreachable,
          kExprEnd,
          kExprI32Const, 42,
          kExprLocalGet, 5, // The return continuation (cont_return)
          kExprSwitch, cont_return, tag_to_switch_func,
          // Unreachable because we don't switch back to `target`
          kExprUnreachable,
      ]).exportFunc();

  let switch_func = builder.addFunction("switch_func", sig_switch_func)
      .addBody([
          ...wasmI32Const(10),
          ...wasmI64Const(20n),
          ...wasmF32Const(3.0),
          ...wasmF64Const(4.0),
          kExprGlobalGet, g_ref.index,
          kExprRefFunc, target.index,
          kExprContNew, cont_target,
          kExprSwitch, cont_target, tag_to_target,
          // switch pushes the results of tag_to_target: i32, cont
          kExprDrop, // drop the dummy cont
          kExprReturn,
      ]).exportFunc();

  builder.addFunction("main", kSig_i_v)
      .addBody([
          kExprRefFunc, switch_func.index,
          kExprContNew, cont_switch_func,
          kExprResume, cont_switch_func, 2,
            kOnSwitch, tag_to_target,
            kOnSwitch, tag_to_switch_func,
      ]).exportFunc();

  let ref = 123;
  let instance = builder.instantiate();
  instance.exports.g_ref.value = ref;
  assertEquals(42, instance.exports.main());
})();

(function TestSwitchBackIntercepted() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_v_v = builder.addType(kSig_v_v);
  let cont_v_v = builder.addCont(sig_v_v);
  // Target of switch must take a continuation as its last parameter.
  let sig_v_c = builder.addType(makeSig([wasmRefNullType(cont_v_v)], []));
  let cont_v_c = builder.addCont(sig_v_c);
  // Target for switch back: must also take a continuation.
  let sig_v_c2 = builder.addType(makeSig([wasmRefNullType(cont_v_c)], []));
  let cont_v_c2 = builder.addCont(sig_v_c2);

  let tag0 = builder.addTag(kSig_v_v);
  let g = builder.addGlobal(kWasmI32, true).exportAs("g");

  let switcher = builder.addFunction("switcher", sig_v_c2)
      .addBody([
          kExprI32Const, 1,
          kExprGlobalSet, g.index,
          kExprLocalGet, 0, // return cont (type cont_v_c)
          kExprSwitch, cont_v_c, tag0,
          kExprUnreachable,
      ]).exportFunc();

  let switch_func = builder.addFunction("switch_func", sig_v_c)
      .addBody([
          kExprLocalGet, 0, kExprDrop,
          kExprRefFunc, switcher.index,
          kExprContNew, cont_v_c2,
          kExprSwitch, cont_v_c2, tag0,
          kExprDrop,
      ]).exportFunc();

  builder.addFunction("main", kSig_v_v)
      .addBody([
          kExprRefNull, cont_v_v,
          kExprRefFunc, switch_func.index,
          kExprContNew, cont_v_c,
          kExprResume, cont_v_c, 1,
            kOnSwitch, tag0,
      ]).exportFunc();

  let instance = builder.instantiate();
  instance.exports.g.value = 0;
  instance.exports.main();
  assertEquals(1, instance.exports.g.value);
})();

(function TestSwitchToSameStack() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_v_v = builder.addType(kSig_v_v);
  let cont_v_v = builder.addCont(sig_v_v);
  let sig_v_c = builder.addType(makeSig([wasmRefNullType(cont_v_v)], []));
  let cont_v_c = builder.addCont(sig_v_c);
  let tag0 = builder.addTag(kSig_v_v);

  let g_cont = builder.addGlobal(wasmRefNullType(cont_v_c), true);

  let switcher = builder.addFunction("switcher", sig_v_c)
      .addBody([
          kExprLocalGet, 0,
          kExprGlobalGet, g_cont.index,
          kExprSwitch, cont_v_c, tag0,
          kExprDrop,
      ]).exportFunc();

  builder.addFunction("main", kSig_v_v)
      .addBody([
          kExprRefFunc, switcher.index,
          kExprContNew, cont_v_c,
          kExprGlobalSet, g_cont.index,
          kExprRefNull, cont_v_v,
          kExprGlobalGet, g_cont.index,
          kExprResume, cont_v_c, 0,
      ]).exportFunc();

  let instance = builder.instantiate();
  // Switching to a continuation that is already on the stack should fail.
  assertThrows(() => instance.exports.main(), WebAssembly.RuntimeError, /resuming an invalid continuation/);
})();

(function TestNestedMultiParentSuspendAndSwitch() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_v = builder.addCont(sig_i_v);
  let sig_i_c =
      builder.addType(makeSig([wasmRefNullType(cont_i_v)], [kWasmI32]));
  let cont_i_c = builder.addCont(sig_i_c);
  let block_c_i_v = builder.addType(makeSig([], [wasmRefType(cont_i_v)]));

  let tag_outer_suspend = builder.addTag(kSig_v_v);
  let tag_outer_switch = builder.addTag(kSig_i_v);
  let tag_inner = builder.addTag(kSig_v_v);

  let target_s3 = builder.addFunction("target_s3", sig_i_c)
      .addBody([
        kExprLocalGet, 0,
        kExprResume, cont_i_v, 0,
        ...wasmI32Const(100),
        kExprI32Add,
      ]);

  // Leaf stack S2: suspends to outer handler (skipping middle stack S1), then
  // switches to S3 (also skipping S1).
  let leaf_s2 = builder.addFunction("leaf_s2", sig_i_v)
      .addBody([
        // Skips middle_s1 -> handled by outer_s0's on_suspend.
        kExprSuspend, tag_outer_suspend,
        // Skips middle_s1 -> handled by outer_s0's on_switch, switches to S3.
        kExprRefFunc, target_s3.index,
        kExprContNew, cont_i_c,
        kExprSwitch, cont_i_c, tag_outer_switch,
        ...wasmI32Const(20),
      ]);

  // Middle stack S1: only handles tag_inner, so S2's suspend and switch skip
  // past S1 to S0 (exercising handler_child and SwitchStacksForWasmFXSwitch).
  let middle_s1 = builder.addFunction("middle_s1", sig_i_v)
      .addBody([
        kExprBlock, block_c_i_v,
          kExprRefFunc, leaf_s2.index,
          kExprContNew, cont_i_v,
          kExprResume, cont_i_v, 1,
            kOnSuspend, tag_inner, 0,
          kExprReturn,
        kExprEnd,
        kExprDrop,
        ...wasmI32Const(-1),
      ]);

  builder.addDeclarativeElementSegment(
      [target_s3.index, leaf_s2.index, middle_s1.index]);

  // Outer S0 on central stack: catches tag_outer_suspend from S2 (across S1),
  // resumes the returned continuation chain (S1 -> S2), and handles
  // tag_outer_switch (moving S0 parent from S1->S2 chain onto S3).
  builder.addFunction("main", kSig_i_v)
      .addLocals(wasmRefNullType(cont_i_v), 1)
      .addBody([
        kExprBlock, block_c_i_v,
          kExprRefFunc, middle_s1.index,
          kExprContNew, cont_i_v,
          kExprResume, cont_i_v, 2,
            kOnSuspend, tag_outer_suspend, 0,
            kOnSwitch, tag_outer_switch,
          kExprReturn,
        kExprEnd,
        kExprLocalSet, 0,
        kExprLocalGet, 0,
        kExprResume, cont_i_v, 1,
          kOnSwitch, tag_outer_switch,
      ]).exportFunc();

  let instance = builder.instantiate();
  assertEquals(120, instance.exports.main());
})();

(function TestSwitchToMultiStackSuspendedChain() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_v = builder.addCont(sig_i_v);
  let sig_i_i = builder.addType(kSig_i_i);
  let cont_i_i = builder.addCont(sig_i_i);
  let sig_i_c =
      builder.addType(makeSig([wasmRefNullType(cont_i_i)], [kWasmI32]));
  let cont_i_c = builder.addCont(sig_i_c);
  let block_c_i_c = builder.addType(makeSig([], [wasmRefType(cont_i_c)]));

  // tag_chain resumes with (ref null cont_i_i), so suspending via tag_chain
  // produces a cont_i_c continuation ready for kExprSwitch with tag_switch.
  let tag_chain =
      builder.addTag(makeSig([], [wasmRefNullType(cont_i_i)]));
  let tag_switch = builder.addTag(kSig_i_v);

  // Target chain leaf suspends across chain_mid (0 handlers) -> suspended
  // continuation holds 2 stacks (chain_leaf -> chain_mid).
  let chain_leaf = builder.addFunction("chain_leaf", sig_i_v)
      .addLocals(wasmRefNullType(cont_i_i), 1)
      .addBody([
        kExprSuspend, tag_chain,
        kExprLocalSet, 0,
        ...wasmI32Const(10),
        kExprLocalGet, 0,
        kExprResume, cont_i_i, 0,
        ...wasmI32Const(55),
        kExprI32Add,
      ]);
  let chain_mid = builder.addFunction("chain_mid", sig_i_v)
      .addBody([
        kExprRefFunc, chain_leaf.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 0,
        ...wasmI32Const(100),
        kExprI32Add,
      ]);

  let origin = builder.addFunction("origin", sig_i_v)
      .addLocals(wasmRefNullType(cont_i_c), 1)
      .addBody([
        // Build a 2-stack suspended chain (chain_leaf -> chain_mid) via
        // kOnSuspend.
        kExprBlock, block_c_i_c,
          kExprRefFunc, chain_mid.index,
          kExprContNew, cont_i_v,
          kExprResume, cont_i_v, 1,
            kOnSuspend, tag_chain, 0,
          kExprReturn,
        kExprEnd,
        kExprLocalSet, 0,
        // Switch onto that 2-stack suspended chain (exercises tail walk).
        kExprLocalGet, 0,
        kExprSwitch, cont_i_c, tag_switch,
      ]);

  builder.addDeclarativeElementSegment(
      [chain_leaf.index, chain_mid.index, origin.index]);

  builder.addFunction("main", kSig_i_v)
      .addBody([
        kExprRefFunc, origin.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 1,
          kOnSwitch, tag_switch,
      ]).exportFunc();

  let instance = builder.instantiate();
  assertEquals(165, instance.exports.main());
})();

(function TestSwitchUnderSecondaryHandlerWithGC() {
  print(arguments.callee.name);
  // Exercises fused switch when the handler parent itself runs on a secondary
  // stack and becomes clean (contains_only_old_pointers_ == true) before the
  // switch, verifying parent stays intact across subsequent minor GCs.
  let builder = new WasmModuleBuilder();
  let struct = builder.addStruct([makeField(kWasmI32, true)]);
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_v = builder.addCont(sig_i_v);
  let sig_i_c =
      builder.addType(makeSig([wasmRefNullType(cont_i_v)], [kWasmI32]));
  let cont_i_c = builder.addCont(sig_i_c);
  let gc_major = builder.addImport('m', 'gc_major', kSig_v_v);
  let gc_minor = builder.addImport('m', 'gc_minor', kSig_v_v);
  let tag_switch = builder.addTag(kSig_i_v);

  let target = builder.addFunction("target", sig_i_c)
      .addLocals(wasmRefNullType(struct), 1)
      .addBody([
        kExprCallFunction, gc_minor,
        ...wasmI32Const(7),
        kGCPrefix, kExprStructNew, struct,
        kExprLocalSet, 1,
        kExprCallFunction, gc_minor,
        kExprLocalGet, 1,
        kGCPrefix, kExprStructGet, struct, 0,
      ]);

  let origin = builder.addFunction("origin", sig_i_v)
      .addBody([
        kExprCallFunction, gc_minor,
        kExprCallFunction, gc_major,
        kExprRefFunc, target.index,
        kExprContNew, cont_i_c,
        kExprSwitch, cont_i_c, tag_switch,
        kExprUnreachable,
      ]);

  let outer = builder.addFunction("outer", sig_i_v)
      .addLocals(wasmRefNullType(struct), 1)
      .addBody([
        ...wasmI32Const(42),
        kGCPrefix, kExprStructNew, struct,
        kExprLocalSet, 0,
        kExprRefFunc, origin.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 1,
          kOnSwitch, tag_switch,
        kExprCallFunction, gc_minor,
        kExprLocalGet, 0,
        kGCPrefix, kExprStructGet, struct, 0,
        kExprI32Add,
      ]);

  builder.addDeclarativeElementSegment(
      [target.index, origin.index, outer.index]);

  builder.addFunction("main", kSig_i_v)
      .addBody([
        kExprRefFunc, outer.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 0,
      ]).exportFunc();

  let instance = builder.instantiate({m: {
    gc_major: () => gc(),
    gc_minor: () => gc({type: 'minor'}),
  }});
  assertEquals(49, instance.exports.main());
})();

(function TestSwitchReenteredCentralStackParent() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_v = builder.addCont(sig_i_v);
  let sig_i_c = builder.addType(makeSig([wasmRefNullType(cont_i_v)], [kWasmI32]));
  let cont_i_c = builder.addCont(sig_i_c);
  let tag_switch = builder.addTag(kSig_i_v);

  let js_reenter = builder.addImport('m', 'reenter', kSig_i_v);
  let js_in_target = builder.addImport('m', 'in_target', kSig_i_v);
  let js_after_return = builder.addImport('m', 'after_return', kSig_i_i);

  let target = builder.addFunction('target', sig_i_c)
      .addBody([
        kExprCallFunction, js_in_target,
      ]);

  let origin = builder.addFunction('origin', sig_i_v)
      .addBody([
        kExprRefFunc, target.index,
        kExprContNew, cont_i_c,
        kExprSwitch, cont_i_c, tag_switch,
        kExprUnreachable,
      ]);

  // Runs on the re-entered central stack (invoked from JS inside outer).
  builder.addFunction('inner_driver', kSig_i_v)
      .addBody([
        kExprRefFunc, origin.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 1,
          kOnSwitch, tag_switch,
      ]).exportFunc();

  let outer = builder.addFunction('outer', sig_i_v)
      .addBody([
        kExprCallFunction, js_reenter,
        kExprCallFunction, js_after_return,
      ]);

  builder.addDeclarativeElementSegment([target.index, origin.index, outer.index]);

  builder.addFunction('main', kSig_i_v)
      .addBody([
        kExprRefFunc, outer.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 0,
      ]).exportFunc();

  let instance;
  instance = builder.instantiate({m: {
    reenter: () => instance.exports.inner_driver() + 1,
    in_target: () => 10,
    after_return: (x) => x + 2,
  }});
  assertEquals(13, instance.exports.main());
})();

(function TestSwitchAcrossJSFrameTraps() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_v_v = builder.addType(kSig_v_v);
  let cont_v_v = builder.addCont(sig_v_v);
  let sig_v_c = builder.addType(makeSig([wasmRefNullType(cont_v_v)], []));
  let cont_v_c = builder.addCont(sig_v_c);
  let tag_switch = builder.addTag(kSig_v_v);
  let js_bridge = builder.addImport('m', 'bridge', kSig_v_v);

  let target = builder.addFunction('target', sig_v_c).addBody([]);

  let inner_child = builder.addFunction('inner_child', sig_v_v)
      .addBody([
        kExprRefFunc, target.index,
        kExprContNew, cont_v_c,
        kExprSwitch, cont_v_c, tag_switch,
      ]);

  // Runs on the central stack inside js_bridge with no switch handler.
  builder.addFunction('inner_resume', kSig_v_v)
      .addBody([
        kExprRefFunc, inner_child.index,
        kExprContNew, cont_v_v,
        kExprResume, cont_v_v, 0,
      ]).exportFunc();

  let origin = builder.addFunction('origin', sig_v_v)
      .addBody([
        kExprCallFunction, js_bridge,
      ]);

  builder.addDeclarativeElementSegment(
      [target.index, inner_child.index, origin.index]);

  builder.addFunction('main', kSig_v_v)
      .addBody([
        kExprRefFunc, origin.index,
        kExprContNew, cont_v_v,
        kExprResume, cont_v_v, 1,
          kOnSwitch, tag_switch,
      ]).exportFunc();

  let instance;
  instance = builder.instantiate({m: {
    bridge: () => instance.exports.inner_resume(),
  }});
  assertThrows(() => instance.exports.main(),
               WebAssembly.RuntimeError, /WasmFX: unhandled suspend/);
})();

(function TestSwitchTargetThrowsOverSplicedChain() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_v = builder.addCont(sig_i_v);
  let sig_i_c = builder.addType(makeSig([wasmRefNullType(cont_i_v)], [kWasmI32]));
  let cont_i_c = builder.addCont(sig_i_c);
  let tag_switch = builder.addTag(kSig_i_v);
  let tag_exn = builder.addTag(kSig_v_i);

  let thrower = builder.addFunction('thrower', sig_i_v)
      .addBody([
        ...wasmI32Const(99),
        kExprThrow, tag_exn,
      ]);

  let target = builder.addFunction('target', sig_i_c)
      .addBody([
        kExprRefFunc, thrower.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 0,
      ]);

  let mid = builder.addFunction('mid', sig_i_v)
      .addBody([
        kExprRefFunc, target.index,
        kExprContNew, cont_i_c,
        kExprSwitch, cont_i_c, tag_switch,
        kExprUnreachable,
      ]);

  let origin = builder.addFunction('origin', sig_i_v)
      .addBody([
        kExprRefFunc, mid.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 0,
      ]);

  builder.addDeclarativeElementSegment(
      [thrower.index, target.index, mid.index, origin.index]);

  builder.addFunction('main', kSig_i_v)
      .addBody([
        kExprBlock, kWasmI32,
          kExprTryTable, kWasmI32, 1, kCatchNoRef, tag_exn, 0,
            kExprRefFunc, origin.index,
            kExprContNew, cont_i_v,
            kExprResume, cont_i_v, 1,
              kOnSwitch, tag_switch,
          kExprEnd,
          kExprReturn,
        kExprEnd,
      ]).exportFunc();

  let instance = builder.instantiate();
  assertEquals(99, instance.exports.main());
})();

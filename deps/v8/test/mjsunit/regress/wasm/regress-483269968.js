// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --wasm-wasmfx --expose-gc --single-threaded

d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

let builder = new WasmModuleBuilder();
let sig_r_r = builder.addType(kSig_r_r);
let sig_r_v = builder.addType(kSig_r_v);
let cont_r_r = builder.addCont(sig_r_r);
let cont_r_v = builder.addCont(sig_r_v);

let g = builder.addGlobal(kWasmExternRef, true).exportAs('g');
let fill = builder.addImport("m", "fill", kSig_v_v);

let target = builder.addFunction("target", sig_r_r)
    .addBody([
        kExprLocalGet, 0,
        kExprGlobalSet, g.index,
        kExprLocalGet, 0
    ]).exportFunc();

builder.addFunction("trigger", kSig_v_r)
    .addBody([
        kExprLocalGet, 0,
        kExprRefFunc, target.index,
        kExprContNew, cont_r_r,
        kExprCallFunction, fill,
        kExprContBind, cont_r_r, cont_r_v,
        kExprResume, cont_r_v, 0,
        kExprDrop,
    ]).exportFunc();

let instance = builder.instantiate({m: {fill: () => %SimulateNewspaceFull()}});

let ref = {};
instance.exports.trigger(ref);

let stale = instance.exports.g.value;
assertEquals(ref, stale);

// Also exercise slow-path young allocation in AllocateContinuation() for
// `suspend` and `switch` while active_stack->stack_obj_ is in young space.
(function TestSuspendAndSwitchSimulateNewspaceFull() {
  let builder = new WasmModuleBuilder();
  builder.startRecGroup();
  let sig_i_i = builder.addType(kSig_i_i);
  let cont_i_i = builder.addCont(sig_i_i);
  let sig_i_v = builder.addType(kSig_i_v);
  let cont_i_v = builder.addCont(sig_i_v);
  let sig_i_c =
      builder.addType(makeSig([wasmRefNullType(cont_i_i)], [kWasmI32]));
  let cont_i_c = builder.addCont(sig_i_c);
  builder.endRecGroup();

  let tag_yield = builder.addTag(kSig_v_v);
  let tag_switch = builder.addTag(kSig_i_v);
  let fill = builder.addImport("m", "fill", kSig_v_v);
  let g_cont_i = builder.addGlobal(wasmRefNullType(cont_i_i), true);

  let suspender = builder.addFunction("suspender", sig_i_v)
      .addBody([
        kExprCallFunction, fill,
        kExprSuspend, tag_yield,
        ...wasmI32Const(10),
      ]);

  let switch_target = builder.addFunction("switch_target", sig_i_c)
      .addBody([
        kExprLocalGet, 0,
        kExprGlobalSet, g_cont_i.index,
        ...wasmI32Const(32),
      ]);

  let switcher = builder.addFunction("switcher", sig_i_v)
      .addBody([
        kExprRefFunc, switch_target.index,
        kExprContNew, cont_i_c,
        kExprCallFunction, fill,
        kExprSwitch, cont_i_c, tag_switch,
      ]);

  builder.addDeclarativeElementSegment(
      [suspender.index, switch_target.index, switcher.index]);

  let block_i_v = builder.addType(makeSig([], [wasmRefType(cont_i_v)]));
  builder.addFunction("run", kSig_i_v)
      .addBody([
        kExprBlock, block_i_v,
          kExprRefFunc, suspender.index,
          kExprContNew, cont_i_v,
          kExprResume, cont_i_v, 1, kOnSuspend, tag_yield, 0,
          kExprUnreachable,
        kExprEnd,
        kExprResume, cont_i_v, 0,
        kExprRefFunc, switcher.index,
        kExprContNew, cont_i_v,
        kExprResume, cont_i_v, 1, kOnSwitch, tag_switch,
        ...wasmI32Const(100),
        kExprGlobalGet, g_cont_i.index,
        kExprResume, cont_i_i, 0,
        kExprI32Add,
        kExprI32Add,
      ]).exportFunc();

  let inst = builder.instantiate({m: {fill: () => %SimulateNewspaceFull()}});
  assertEquals(142, inst.exports.run());
})();

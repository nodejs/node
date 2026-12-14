// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --stack-size=160 --sim-stack-size=160

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

function findMaxDepth(probe) {
  let lo = 0;
  let hi = 16;
  while (probe(hi)) {
    lo = hi;
    hi *= 2;
  }
  while (hi - lo > 1) {
    let mid = (lo + hi) >> 1;
    if (probe(mid)) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  return lo;
}

// Repeat {pattern} {count} times into a Uint8Array in O(log count) copies to
// avoid slow per-byte JS loops on simulator debug builds.
function repeatBytes(pattern, count) {
  const len = pattern.length;
  const out = new Uint8Array(len * count);
  if (count === 0) return out;
  out.set(pattern, 0);
  let filled = len;
  while (filled < out.length) {
    const copyLen = Math.min(filled, out.length - filled);
    out.set(out.subarray(0, copyLen), filled);
    filled += copyLen;
  }
  return out;
}

function concatBytes(...parts) {
  let total = 0;
  for (const p of parts) total += p.length;
  const out = new Uint8Array(total);
  let offset = 0;
  for (const p of parts) {
    out.set(p, offset);
    offset += p.length;
  }
  return out;
}

// Exercises three stack-limit deopt scenarios in a single module:
// 1. Deopting at a call_ref with many constant arguments and a register-held
//    funcref must not inflate the Liftoff deopt frame size relative to normal
//    Liftoff compilation.
// 2. Same scenario for call_indirect with a register-held table index.
// 3. A branch eliminated by TurboFan after speculative inlining may still
//    execute in Liftoff after deopt and push many outgoing call arguments
//    without re-running Liftoff's prologue stack check; Turboshaft's entry
//    stack check must reserve Liftoff's max_pushed_argument_slots.
(function TestDeoptNearStackLimit() {
  const kCallParams = 200;
  const kDeadBranchParams = 1000;
  const kBigCalleeLive = 400;
  const kCoarseLocals = 512;  // ~4 KB Liftoff frame per coarse recursion step.

  const builder = new WasmModuleBuilder();

  const calleeSig = builder.addType(
      makeSig(new Array(kCallParams).fill(kWasmI64), [kWasmI32]));
  // Pass a dummy i32 before funcref so funcref is not in the CallRefIC vector
  // return register (avoiding a ParallelMove spill slot in normal Liftoff).
  const fCallRefSig =
      builder.addType(makeSig([kWasmI32, wasmRefType(calleeSig)], [kWasmI32]));
  const fCallIndirectSig = builder.addType(makeSig([kWasmI32], [kWasmI32]));
  const smallSig = builder.addType(kSig_i_v);
  const bigSig =
      builder.addType(makeSig(new Array(kDeadBranchParams).fill(kWasmI64), []));
  const fDeadBranchSig =
      builder.addType(makeSig([wasmRefType(smallSig)], [kWasmI32]));

  const imported = builder.addImport('m', 'get', kSig_l_v);
  const globalSum = builder.addGlobal(kWasmI64, true, false);

  const pushCallArgs = repeatBytes([kExprI64Const, 0], kCallParams);
  const pushDeadBranchArgs = repeatBytes([kExprI64Const, 0], kDeadBranchParams);

  // 1) call_ref with many constant arguments and a register-held funcref.
  const callee1 = builder.addFunction('callee1', calleeSig)
                      .addBody([kExprI32Const, 1])
                      .exportFunc();
  const callee2 = builder.addFunction('callee2', calleeSig)
                      .addBody([kExprI32Const, 2])
                      .exportFunc();

  const fCallRef =
      builder.addFunction('fCallRef', fCallRefSig)
          .addBodyWithEnd(concatBytes(
              pushCallArgs,
              [kExprLocalGet, 1, kExprCallRef, calleeSig, kExprEnd]))
          .exportFunc();

  // 2) call_indirect with many constant arguments and a register-held index.
  const calleeTable = builder.addTable(kWasmFuncRef, 2, 2);
  builder.addActiveElementSegment(
      calleeTable.index, wasmI32Const(0),
      [[kExprRefFunc, callee1.index], [kExprRefFunc, callee2.index]],
      kWasmFuncRef);

  const fCallIndirect = builder.addFunction('fCallIndirect', fCallIndirectSig)
                            .addBodyWithEnd(concatBytes(
                                pushCallArgs,
                                [
                                  kExprLocalGet, 0, kExprCallIndirect,
                                  calleeSig, calleeTable.index, kExprEnd
                                ]))
                            .exportFunc();

  // 3) Outgoing args pushed in a branch eliminated by TurboFan after
  // speculative inlining. bigCallee keeps ~3.2 KB of i64 values live across a
  // call (< 4 KB TurboFan pre-check threshold) so entering it right after
  // pushing 8 KB of outgoing args would exceed Isolate::StackOverflow's slack
  // if fDeadBranch did not reserve them.
  const small1 = builder.addFunction('small1', smallSig)
                     .addBody([kExprI32Const, 0])
                     .exportFunc();
  const small2 = builder.addFunction('small2', smallSig)
                     .addBody([kExprI32Const, 1])
                     .exportFunc();

  const bigCallee =
      builder.addFunction('bigCallee', bigSig)
          .addBodyWithEnd(concatBytes(
              [kExprCallFunction, imported, kExprLocalTee, 0, kExprLocalTee, 1],
              repeatBytes(
                  [
                    kExprLocalGet, 1, kExprLocalGet, 0, kExprI64Mul,
                    kExprLocalTee, 1
                  ],
                  kBigCalleeLive - 1),
              [kExprCallFunction, imported, kExprDrop],
              repeatBytes([kExprI64Add], kBigCalleeLive - 1),
              [kExprGlobalSet, globalSum.index, kExprEnd]))
          .exportFunc();

  const fDeadBranch =
      builder.addFunction('fDeadBranch', fDeadBranchSig)
          .addBodyWithEnd(concatBytes(
              [kExprLocalGet, 0, kExprCallRef, smallSig, kExprIf, kWasmVoid],
              pushDeadBranchArgs,
              [
                kExprCallFunction, bigCallee.index, kExprEnd, kExprI32Const, 3,
                kExprEnd
              ]))
          .exportFunc();

  // Call each test function through its own table so it is not inlined into
  // recurFine.
  const callRefTable = builder.addTable(
      wasmRefType(fCallRefSig), 1, 1, [kExprRefFunc, fCallRef.index]);
  const callIndirectTable = builder.addTable(
      wasmRefType(fCallIndirectSig), 1, 1, [kExprRefFunc, fCallIndirect.index]);
  const deadBranchTable = builder.addTable(
      wasmRefType(fDeadBranchSig), 1, 1, [kExprRefFunc, fDeadBranch.index]);

  const gCalleeRef = builder.addGlobal(
      wasmRefType(calleeSig), true, false, [kExprRefFunc, callee2.index]);
  const gSmallRef = builder.addGlobal(
      wasmRefType(smallSig), true, false, [kExprRefFunc, small2.index]);

  const recurFineSig =
      builder.addType(makeSig([kWasmI32, kWasmI32], [kWasmI32]));
  const recurFine = builder.addFunction('recurFine', recurFineSig);
  recurFine.addBody([
    kExprLocalGet, 0,
    kExprIf, kWasmI32,
      kExprLocalGet, 0, kExprI32Const, 1, kExprI32Sub,
      kExprLocalGet, 1,
      kExprCallFunction, recurFine.index,
    kExprElse,
      kExprLocalGet, 1, kExprI32Const, 1, kExprI32Eq,
      kExprIf, kWasmI32,
        kExprI32Const, 0,
        kExprGlobalGet, gCalleeRef.index,
        kExprI32Const, 0,
        kExprCallIndirect, fCallRefSig, callRefTable.index,
      kExprElse,
        kExprLocalGet, 1, kExprI32Const, 2, kExprI32Eq,
        kExprIf, kWasmI32,
          kExprI32Const, 1,
          kExprI32Const, 0,
          kExprCallIndirect, fCallIndirectSig, callIndirectTable.index,
        kExprElse,
          kExprLocalGet, 1, kExprI32Const, 3, kExprI32Eq,
          kExprIf, kWasmI32,
            kExprGlobalGet, gSmallRef.index,
            kExprI32Const, 0,
            kExprCallIndirect, fDeadBranchSig, deadBranchTable.index,
          kExprElse,
            kExprI32Const, 0,
          kExprEnd,
        kExprEnd,
      kExprEnd,
    kExprEnd,
  ]);

  // Keep recurCoarse in Liftoff so its unused i64 locals consume ~4 KB per
  // frame, reaching the stack limit in dozens of calls rather than thousands.
  const recurCoarseSig =
      builder.addType(makeSig([kWasmI32, kWasmI32, kWasmI32], [kWasmI32]));
  const recurCoarse = builder.addFunction('recurCoarse', recurCoarseSig)
                          .addLocals(kWasmI64, kCoarseLocals);
  recurCoarse
      .addBody([
        kExprLocalGet, 0,
        kExprIf, kWasmI32,
          kExprLocalGet, 0, kExprI32Const, 1, kExprI32Sub,
          kExprLocalGet, 1,
          kExprLocalGet, 2,
          kExprCallFunction, recurCoarse.index,
        kExprElse,
          kExprLocalGet, 1,
          kExprLocalGet, 2,
          kExprCallFunction, recurFine.index,
        kExprEnd,
      ])
      .exportFunc();

  const instance = builder.instantiate({m: {get: () => 3n}});
  const {
    fCallRef: wasmCallRef,
    fCallIndirect: wasmCallIndirect,
    fDeadBranch: wasmDeadBranch,
    bigCallee: wasmBigCallee,
    recurCoarse: wasmRecur,
    callee1: c1,
    small1: s1,
  } = instance.exports;

  assertEquals(1, wasmCallRef(0, c1));
  assertEquals(1, wasmCallIndirect(0));
  assertEquals(3, wasmDeadBranch(s1));
  %WasmTierUpFunction(wasmCallRef);
  %WasmTierUpFunction(wasmCallIndirect);
  %WasmTierUpFunction(wasmBigCallee);
  %WasmTierUpFunction(wasmDeadBranch);

  const probe = (coarse, fine) => {
    try {
      wasmRecur(coarse, fine, 0);
      return true;
    } catch (e) {
      assertInstanceof(e, RangeError);
      return false;
    }
  };

  const maxCoarse = findMaxDepth(c => probe(c, 0));
  const baseCoarse = Math.max(0, maxCoarse - 1);
  const maxFine = findMaxDepth(f => probe(baseCoarse, f));

  // Walk downwards from the stack limit: each target must throw RangeError
  // until there is room for both the Liftoff frame and outgoing arguments,
  // then deopt cleanly.
  function walkDownAndDeopt(mode, expected) {
    const tryCall = (coarse, fine) => {
      try {
        assertEquals(expected, wasmRecur(coarse, fine, mode));
        return true;
      } catch (e) {
        assertInstanceof(e, RangeError);
        return false;
      }
    };

    // Start slightly below maxFine (delta = 4, ~200 B free) so small callees
    // like small2 still fit if a buggy function deopts without reserving space
    // for its Liftoff frame / outgoing args.
    for (let delta = 4; delta < maxFine; delta *= 4) {
      if (tryCall(baseCoarse, maxFine - delta)) return;
    }
    for (let step = 0; step <= baseCoarse; step = step == 0 ? 1 : step * 4) {
      if (tryCall(baseCoarse - step, 0)) return;
    }
    assertTrue(tryCall(0, 0));
  }

  walkDownAndDeopt(1, 2);
  walkDownAndDeopt(2, 2);
  walkDownAndDeopt(3, 3);
})();

// Verify that live tagged registers saved on the stack by the out-of-line
// deopt stub are properly visited by GC when WasmLiftoffDeoptFinish allocates
// a feedback vector for a second instance.
(function TestDeoptOutOfLineSafepointMultiInstance() {
  const builder = new WasmModuleBuilder();
  const calleeSig = builder.addType(kSig_v_v);
  const fSig = builder.addType(
      makeSig([kWasmExternRef, wasmRefType(calleeSig)], [kWasmExternRef]));

  builder.addFunction('callee1', calleeSig).addBody([]).exportFunc();
  builder.addFunction('callee2', calleeSig).addBody([]).exportFunc();

  // Keep externref (local 0) live across the deopting call_ref and return it.
  builder.addFunction('f', fSig)
      .addBody([kExprLocalGet, 0, kExprLocalGet, 1, kExprCallRef, calleeSig])
      .exportFunc();

  const module = builder.toModule();
  const inst1 = new WebAssembly.Instance(module);
  const inst2 = new WebAssembly.Instance(module);

  const obj1 = {tag: 'one'};
  const obj2 = {tag: 'two'};
  assertSame(obj1, inst1.exports.f(obj1, inst1.exports.callee1));
  %WasmTierUpFunction(inst1.exports.f);
  // Deopt on inst2, which has no feedback vector for f yet.
  assertSame(obj2, inst2.exports.f(obj2, inst2.exports.callee2));
})();

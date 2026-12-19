// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Helper: builds a diamond whose else-branch is unreachable (traps on
// ref.as_non_null) and contains a nested conditional ref.cast on `var_idx`.
// When `var_idx`'s type widens across loop iterations, the nested cast goes
// from a no-op to modifying `var_idx` in the snapshot table, which previously
// caused the unreachable inner merge to flip `var_idx` from a concrete type to
// bottom and non-monotonically narrow the outer merge's Phi.
function makeUnreachableCastDiamond(
    reachable_struct, var_idx, cast_struct, structA) {
  let alloc = reachable_struct === structA
      ? [kExprI32Const, 1, kGCPrefix, kExprStructNew, structA]
      : [kExprI64Const, 2, kGCPrefix, kExprStructNew, reachable_struct];
  return [
    kExprLocalGet, 0,
    kExprIf, kStructRefCode,
      ...alloc,
    kExprElse,
      kExprRefNull, structA,
      kExprRefAsNonNull,
      kExprDrop,
      kExprLocalGet, 0,
      kExprIf, kWasmVoid,
        kExprLocalGet, var_idx,
        kGCPrefix, kExprRefCast, cast_struct,
        kExprDrop,
      kExprEnd,
      kExprLocalGet, var_idx,
    kExprEnd,
  ];
}

// Test 1: Non-monotonic narrowing across nested loops previously caused the
// middle loop header to transition from reachable to unreachable when
// reprocessed at its backedge, hitting DCHECK(!type.is_uninhabited()) in
// WasmGCTypeAnalyzer::CreateMergeSnapshot.
(function TestLoopHeaderBecomesUnreachable() {
  const builder = new WasmModuleBuilder();
  const structA = builder.addStruct([makeField(kWasmI32, true)]);
  const structB = builder.addStruct([makeField(kWasmI64, true)]);

  builder.addFunction('main', makeSig([kWasmI32], []))
      .addLocals(kWasmStructRef, 3)
      .addBody([
        kExprI32Const, 1,
        kGCPrefix, kExprStructNew, structA,
        kExprLocalSet, 1,
        kExprI32Const, 1,
        kGCPrefix, kExprStructNew, structA,
        kExprLocalSet, 2,
        kExprLoop, kWasmVoid,
          ...makeUnreachableCastDiamond(structB, 1, structA, structA),
          kExprLocalSet, 3,
          kExprLoop, kWasmVoid,
            kExprLocalGet, 3,
            kGCPrefix, kExprRefCast, structA,
            kExprDrop,
            kExprLocalGet, 0,
            kExprIf, kWasmVoid,
              // Inner loop prevents peeling/unrolling of the middle loop.
              kExprLoop, kWasmVoid,
                kExprLocalGet, 0,
                kExprBrIf, 0,
              kExprEnd,
              ...makeUnreachableCastDiamond(structB, 2, structA, structA),
              kExprLocalSet, 3,
              kExprBr, 1,
            kExprEnd,
          kExprEnd,
          kExprI64Const, 3,
          kGCPrefix, kExprStructNew, structB,
          kExprLocalSet, 1,
          kExprI64Const, 3,
          kGCPrefix, kExprStructNew, structB,
          kExprLocalSet, 2,
          kExprLocalGet, 0,
          kExprBrIf, 0,
        kExprEnd,
      ])
      .exportFunc();

  const instance = builder.instantiate();
  %WasmTierUpFunction(instance.exports.main);
  assertTraps(kTrapNullDereference, () => instance.exports.main(0));
  assertTraps(kTrapIllegalCast, () => instance.exports.main(1));
})();

// Test 2: Two mutually-feeding unreachable-cast diamonds in a single loop
// previously caused WasmGCTypeAnalyzer::Run to oscillate infinitely between
// ((ref exact 0), (ref exact 1)) and ((ref struct), (ref struct)).
(function TestNonMonotonicOscillationTerminates() {
  const builder = new WasmModuleBuilder();
  const structA = builder.addStruct([makeField(kWasmI32, true)]);
  const structB = builder.addStruct([makeField(kWasmI64, true)]);

  builder.addFunction('osc', makeSig([kWasmI32], []))
      .addLocals(kWasmStructRef, 4)
      .addBody([
        kExprI32Const, 1,
        kGCPrefix, kExprStructNew, structA,
        kExprLocalSet, 1,
        kExprI64Const, 2,
        kGCPrefix, kExprStructNew, structB,
        kExprLocalSet, 2,
        kExprLoop, kWasmVoid,
          // Unreachable inner loop prevents peeling/unrolling in earlier
          // phases without contributing stale snapshots to the outer loop body.
          kExprLocalGet, 0,
          kExprIf, kWasmVoid,
            kExprRefNull, structA,
            kExprRefAsNonNull,
            kExprDrop,
            kExprLoop, kWasmVoid,
              kExprLocalGet, 0,
              kExprBrIf, 0,
            kExprEnd,
          kExprEnd,
          ...makeUnreachableCastDiamond(structA, 2, structB, structA),
          kExprLocalSet, 3,
          ...makeUnreachableCastDiamond(structB, 1, structA, structA),
          kExprLocalSet, 4,
          kExprLocalGet, 3,
          kExprLocalSet, 1,
          kExprLocalGet, 4,
          kExprLocalSet, 2,
          kExprLocalGet, 0,
          kExprBrIf, 0,
        kExprEnd,
      ])
      .exportFunc();

  const instance = builder.instantiate();
  %WasmTierUpFunction(instance.exports.osc);
  assertTraps(kTrapNullDereference, () => instance.exports.osc(0));
})();

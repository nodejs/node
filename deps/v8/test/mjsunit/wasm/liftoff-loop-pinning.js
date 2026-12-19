// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Disable dynamic tiering so Liftoff emits a loop-header StackCheck and
// %ScheduleGCInStackCheck() deterministically runs GC inside the loop while
// pinned WasmGC reference locals are live in registers (--expose-gc is
// required by RequestGarbageCollectionForTesting).
// Flags: --expose-gc --allow-natives-syntax --no-wasm-dynamic-tiering

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

(function TestLoopPinnedRefLocalsSurviveStackCheckGC() {
  const builder = new WasmModuleBuilder();
  const struct_type = builder.addStruct([makeField(kWasmI32, true)]);
  const schedule_gc_import = builder.addImport('env', 'schedule_gc', kSig_v_v);

  // All calls occur before the loop, so `has_calls_in_loop()` is false and
  // `SpillLocalsForLoop()` keeps both loop-read reference locals (`externref`
  // local 1 and freshly allocated `structref` local 2) pinned in registers
  // across the loop-header stack-check OOL safepoint.
  builder.addFunction(
      'gc_loop_pin_stack_check',
      makeSig([kWasmI32, kWasmExternRef], [kWasmExternRef, kWasmI32]))
      .addLocals(wasmRefNullType(struct_type), 1)
      .addLocals(kWasmI32, 1)
      .addBody([
        kExprCallFunction, schedule_gc_import,
        kExprI32Const, 42,
        kGCPrefix, kExprStructNew, struct_type,
        kExprLocalSet, 2,
        kExprLocalGet, 1,
        kExprLocalSet, 1,
        kExprLoop, kWasmVoid,
          kExprLocalGet, 1, kExprDrop,
          kExprLocalGet, 2, kExprRefAsNonNull,
          kExprLocalGet, 2, kExprRefAsNonNull,
          kGCPrefix, kExprStructGet, struct_type, 0,
          kExprI32Const, 1, kExprI32Add,
          kGCPrefix, kExprStructSet, struct_type, 0,
          kExprLocalGet, 3, kExprI32Const, 1, kExprI32Add,
          kExprLocalTee, 3,
          kExprLocalGet, 0, kExprI32LtS,
          kExprBrIf, 0,
        kExprEnd,
        kExprLocalGet, 1,
        kExprLocalGet, 2, kExprRefAsNonNull,
        kGCPrefix, kExprStructGet, struct_type, 0,
      ])
      .exportFunc();

  const instance = builder.instantiate({
    env: {schedule_gc: () => %ScheduleGCInStackCheck()},
  });
  const obj = {tag: 'alive'};
  const [out, sum] = instance.exports.gc_loop_pin_stack_check(5, obj);
  assertSame(obj, out);
  assertEquals(47, sum);
})();

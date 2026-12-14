// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --no-wasm-lazy-compilation --no-wasm-loop-peeling
// Flags: --no-wasm-inlining --no-wasm-loop-unrolling

// This tests are meant to examine if Turbofan CsaLoadElimination works
// correctly for wasm. The TurboFan graphs can be examined with --trace-turbo.
d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");

// Fresh objects, known offsets
(function LoadEliminationtFreshKnownTest() {
  print(arguments.callee.name);

  let builder = new WasmModuleBuilder();
  let struct = builder.addStruct([makeField(kWasmI32, true),
                                  makeField(kWasmI32, true)]);

  builder.addFunction("main", makeSig([kWasmI32], [kWasmI32]))
    .addLocals(wasmRefNullType(struct), 1)
    .addBody([
      kExprI32Const, 10,  // local1 = struct(10, 100);
      kExprI32Const, 100,
      kGCPrefix, kExprStructNew, struct,
      kExprLocalSet, 1,
      kExprLocalGet, 0,  // Split control based on an unknown value
      kExprIf, kWasmI32,
        kExprLocalGet, 1,  // local1.field1 = 42
        kExprI32Const, 42,
        kGCPrefix, kExprStructSet, struct, 1,
        kExprLocalGet, 1,  // local1.field1
        kGCPrefix, kExprStructGet, struct, 1,
      kExprElse,
        kExprLocalGet, 1,  // local1.field1 = 11
        kExprI32Const, 11,
        kGCPrefix, kExprStructSet, struct, 1,
        kExprLocalGet, 1,  // local1.field1 = 22
        kExprI32Const, 22,
        kGCPrefix, kExprStructSet, struct, 1,
        kExprLocalGet, 1,    // local1.field1 + local1.field1
        kGCPrefix, kExprStructGet, struct, 1,
        kExprLocalGet, 1,
        kGCPrefix, kExprStructGet, struct, 1,
        kExprI32Add,
      kExprEnd,
      kExprLocalGet, 1,  // return if-result * (local1.field1 + local1.field0)
      kGCPrefix, kExprStructGet, struct, 0,
      kExprLocalGet, 1,
      kGCPrefix, kExprStructGet, struct, 1,
      kExprI32Add,
      kExprI32Mul
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  assertEquals(instance.exports.main(1), 42 * (42 + 10));
  assertEquals(instance.exports.main(0), (22 + 22) * (22 + 10));
})();

(function LoadEliminationtConstantKnownTest() {
  print(arguments.callee.name);

  let builder = new WasmModuleBuilder();
  let struct = builder.addStruct([makeField(kWasmI32, true)]);

  let replaced_value = 55
  let param_1_value = 42
  let init_value_1 = 5
  let init_value_2 = 17

  let tester = builder.addFunction("tester", makeSig(
      [wasmRefType(struct), wasmRefType(struct)], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprStructGet, struct, 0,

      kExprLocalGet, 0,
      kExprI32Const, replaced_value,
      kGCPrefix, kExprStructSet, struct, 0,

      // We should eliminate this load and replace it with replaced_value
      kExprLocalGet, 0,
      kGCPrefix, kExprStructGet, struct, 0,

      kExprLocalGet, 1,
      kExprI32Const, param_1_value,
      kGCPrefix, kExprStructSet, struct, 0,

      // Although we could eliminate this load before, we cannot anymore,
      // because the parameters may alias.
      kExprLocalGet, 0,
      kGCPrefix, kExprStructGet, struct, 0,

      kExprI32Add, kExprI32Add
    ]);

  function buildStruct(value) {
    return [kExprI32Const, value,
            kGCPrefix, kExprStructNew, struct];
  }

  builder.addFunction("main_non_aliasing", kSig_i_v)
    .addBody([
      ...buildStruct(init_value_1), ...buildStruct(init_value_2),
      kExprCallFunction, tester.index])
    .exportFunc();

  builder.addFunction("main_aliasing", kSig_i_v)
    .addLocals(wasmRefNullType(struct), 1)
    .addBody([
      ...buildStruct(init_value_1), kExprLocalSet, 0,
      kExprLocalGet, 0, kExprRefAsNonNull,
      kExprLocalGet, 0, kExprRefAsNonNull,
      kExprCallFunction, tester.index])
    .exportFunc();

  let instance = builder.instantiate({});
  assertEquals(init_value_1 + replaced_value + replaced_value,
               instance.exports.main_non_aliasing());
  assertEquals(init_value_1 + replaced_value + param_1_value,
               instance.exports.main_aliasing());
})();

(function LoadEliminationtArbitraryKnownTest() {
  print(arguments.callee.name);

  let builder = new WasmModuleBuilder();
  let struct = builder.addStruct([makeField(kWasmI32, true)]);

  let initial_value = 19;
  let replacing_value_1 = 55;
  let replacing_value_2 = 37;

  let id = builder.addFunction("id", makeSig([wasmRefNullType(struct)],
                                             [wasmRefNullType(struct)]))
      .addBody([kExprLocalGet, 0])

  builder.addFunction("main", kSig_i_v)
    .addLocals(wasmRefNullType(struct), 2)
    .addBody([
      // We store a fresh struct in local0
      kExprI32Const, initial_value,
      kGCPrefix, kExprStructNew, struct,
      kExprLocalSet, 0,

      // We pass it through a function and store it to local1. local1 may now
      // alias with anything.
      kExprLocalGet, 0, kExprCallFunction, id.index, kExprLocalSet, 1,

      kExprLocalGet, 0,
      kExprI32Const, replacing_value_1,
      kGCPrefix, kExprStructSet, struct, 0,

      // We should eliminate this load.
      kExprLocalGet, 0, kGCPrefix, kExprStructGet, struct, 0,

      kExprLocalGet, 1,
      kExprI32Const, replacing_value_2,
      kGCPrefix, kExprStructSet, struct, 0,

      // We should not eliminate this load.
      kExprLocalGet, 0, kGCPrefix, kExprStructGet, struct, 0,

      kExprI32Add])
    .exportFunc();

  let instance = builder.instantiate({});
  assertEquals(replacing_value_1 + replacing_value_2, instance.exports.main());
})();

(function LoadEliminationtFreshUnknownTest() {
  print(arguments.callee.name);

  let builder = new WasmModuleBuilder();
  let array = builder.addArray(kWasmI64);

  // parameter: unknown array index
  builder.addFunction("main", makeSig([kWasmI32], [kWasmI32]))
    .addLocals(wasmRefNullType(array), 1)
    .addBody([
      kExprI32Const, 5,
      kGCPrefix, kExprArrayNewDefault, array,
      kExprLocalSet, 1,

      kExprLocalGet, 1,  // a[i] = i for i = {0..4}
      kExprI32Const, 0,
      kExprI64Const, 0,
      kGCPrefix, kExprArraySet, array,

      kExprLocalGet, 1,
      kExprI32Const, 1,
      kExprI64Const, 1,
      kGCPrefix, kExprArraySet, array,

      kExprLocalGet, 1,
      kExprI32Const, 2,
      kExprI64Const, 2,
      kGCPrefix, kExprArraySet, array,

      kExprLocalGet, 1,
      kExprI32Const, 3,
      kExprI64Const, 3,
      kGCPrefix, kExprArraySet, array,

      kExprLocalGet, 1,
      kExprI32Const, 4,
      kExprI64Const, 4,
      kGCPrefix, kExprArraySet, array,

      // Get a constant index a[4] before setting unknown indices
      kExprLocalGet, 1,
      kExprI32Const, 4,
      kGCPrefix, kExprArrayGet, array,

      kExprLocalGet, 1,  // Set a[local0] = 33
      kExprLocalGet, 0,
      kExprI64Const, 33,
      kGCPrefix, kExprArraySet, array,

      kExprLocalGet, 1,  // Get a[local0]
      kExprLocalGet, 0,
      kGCPrefix, kExprArrayGet, array,

      kExprLocalGet, 1,  // Known index load cannot be eliminated anymore
      kExprI32Const, 3,
      kGCPrefix, kExprArrayGet, array,

      // A load from different unknown index a[local0 + 1] cannot be eliminated
      kExprLocalGet, 1,
      kExprLocalGet, 0,
      kExprI32Const, 1,
      kExprI32Add,
      kGCPrefix, kExprArrayGet, array,

      kExprI64Add, // return a[4] * (a[local0] - (a[3] + a[local0 + 1]))
      kExprI64Sub,
      kExprI64Mul,
      kExprI32ConvertI64  // To not have to worry about BigInts in JS world
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  assertEquals(4 * (33 - (3 + 1)), instance.exports.main(0));
  assertEquals(4 * (33 - (3 + 2)), instance.exports.main(1));
  assertEquals(4 * (33 - (3 + 3)), instance.exports.main(2));
  assertEquals(4 * (33 - (33 + 4)), instance.exports.main(3));
})();

(function LoadEliminationtAllBetsAreOffTest() {
  print(arguments.callee.name);

  let builder = new WasmModuleBuilder();
  let struct = builder.addStruct([makeField(kWasmI32, true)]);
  let array = builder.addArray(kWasmI32);

  let value_0 = 19;
  let value_1 = 55;
  let value_2 = 2;

  let id = builder.addFunction("id", makeSig([wasmRefNullType(array)],
                                             [wasmRefNullType(array)]))
      .addBody([kExprLocalGet, 0])

  // parameters: array, index
  let tester = builder.addFunction("tester",
      makeSig([wasmRefType(array), kWasmI32], [kWasmI32]))
    .addLocals(wasmRefNullType(struct), 1)
    .addLocals(wasmRefNullType(array), 1)
    .addBody([
      // We store a fresh struct in local1
      kExprI32Const, 0,
      kGCPrefix, kExprStructNew, struct,
      kExprLocalSet, 2,

      // We pass the array parameter through a function and store it to local2.
      kExprLocalGet, 0, kExprCallFunction, id.index, kExprLocalSet, 3,

      // Set the parameter array, the fresh struct, then the arbitrary array to
      // an unknown offset.
      kExprLocalGet, 0,
      kExprI32Const, 5,
      kExprI32Const, value_0,
      kGCPrefix, kExprArraySet, array,

      kExprLocalGet, 2,
      kExprI32Const, value_1,
      kGCPrefix, kExprStructSet, struct, 0,

      kExprLocalGet, 3,
      kExprLocalGet, 1,
      kExprI32Const, value_2,
      kGCPrefix, kExprArraySet, array,

      // Neither load can be eliminated.
      kExprLocalGet, 0,
      kExprI32Const, 5,
      kGCPrefix, kExprArrayGet, array,

      kExprLocalGet, 2,
      kGCPrefix, kExprStructGet, struct, 0,

      kExprI32Add]);

  builder.addFunction("main", kSig_i_i)
    .addBody([
      kExprI32Const, 10,
      kGCPrefix, kExprArrayNewDefault, array,
      kExprI32Const, 7,
      kExprCallFunction, tester.index,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  assertEquals(value_0 + value_1, instance.exports.main());
})();

(function WasmLoadEliminationArrayLength() {
  print(arguments.callee.name);

  let builder = new WasmModuleBuilder();
  let array = builder.addArray(kWasmI32);
  builder.addFunction("producer", makeSig([kWasmI32], [wasmRefType(array)]))
    .addBody([kExprLocalGet, 0, kGCPrefix, kExprArrayNewDefault, array])
    .exportFunc();
  let side_effect = builder.addFunction("side_effect", kSig_v_v).addBody([]);
  builder.addFunction("tester", makeSig([wasmRefType(array)], [kWasmI32]))
    .addBody([kExprLocalGet, 0, kGCPrefix, kExprArrayLen,
              kExprI32Const, 1, kExprI32Add,
              kGCPrefix, kExprArrayNewDefault, array,
              kExprCallFunction, side_effect.index,  // unknown side-effect
              kGCPrefix, kExprArrayLen,
              kExprLocalGet, 0, kGCPrefix, kExprArrayLen,
              kExprI32Mul])
    .exportFunc();
  let instance = builder.instantiate();
  assertEquals(10 * 11,
               instance.exports.tester(instance.exports.producer(10)));
})();

(function WasmLoadEliminationUnrelatedTypes() {
  print(arguments.callee.name);

  let builder = new WasmModuleBuilder();
  let struct1 = builder.addStruct([makeField(kWasmI32, true)]);
  let struct2 = builder.addStruct([makeField(kWasmI32, true),
                                   makeField(kWasmI64, true)]);

  builder.addFunction("tester",
      makeSig([wasmRefType(struct1), wasmRefType(struct2)], [kWasmI32]))
    // f(x, y) { y.f = x.f + 10; return y.f * x.f }
    // x.f load in the state should survive y.f store.
    .addBody([kExprLocalGet, 1,
              kExprLocalGet, 0, kGCPrefix, kExprStructGet, struct1, 0,
              kExprI32Const, 10, kExprI32Add,
              kGCPrefix, kExprStructSet, struct2, 0,
              kExprLocalGet, 0, kGCPrefix, kExprStructGet, struct1, 0,
              kExprLocalGet, 1, kGCPrefix, kExprStructGet, struct2, 0,
              kExprI32Mul]);

  builder.instantiate()
})();

(function EscapeAnalysisWithLoadElimination() {
  print(arguments.callee.name);

  let builder = new WasmModuleBuilder();
  let struct1 = builder.addStruct([makeField(kWasmI32, true)]);
  let struct2 = builder.addStruct([makeField(wasmRefNullType(struct1), true)]);

  // TF should eliminate both allocations in this function.
  builder.addFunction("main", kSig_i_i)
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprStructNew, struct1,
      kGCPrefix, kExprStructNew, struct2,
      kGCPrefix, kExprStructGet, struct2, 0,
      kGCPrefix, kExprStructGet, struct1, 0])
    .exportFunc();

  let instance = builder.instantiate({});
  assertEquals(42, instance.exports.main(42));
})();

(function EscapeAnalysisWithInterveningEffect() {
  print(arguments.callee.name);

  let builder = new WasmModuleBuilder();
  let struct1 = builder.addStruct([makeField(kWasmI32, true)]);
  let struct2 = builder.addStruct([makeField(wasmRefNullType(struct1), true)]);

  let nop = builder.addFunction("nop", kSig_v_v).addBody([]);

  // TF should eliminate both allocations in this function, despite the
  // intervening effectful call.
  builder.addFunction("main", kSig_i_i)
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprStructNew, struct1,
      kExprCallFunction, nop.index,
      kGCPrefix, kExprStructNew, struct2,
      kExprLocalGet, 0,
      kExprReturn])
    .exportFunc();

  let instance = builder.instantiate({});
  assertEquals(42, instance.exports.main(42));
})();

(function AllocationFolding() {
  print(arguments.callee.name);
  var builder = new WasmModuleBuilder();

  let struct_index = builder.addStruct([makeField(kWasmI32, true)]);
  let struct_2 = builder.addStruct([
    makeField(wasmRefType(struct_index), false),
    makeField(wasmRefType(struct_index), false)
  ]);

  let global = builder.addGlobal(
      wasmRefNullType(struct_2), true, false, [kExprRefNull, struct_2]);

  // The three alocations should be folded.
  builder.addFunction("main", kSig_i_i)
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprStructNew, struct_index,
      kExprI32Const, 43,
      kGCPrefix, kExprStructNew, struct_index,
      kGCPrefix, kExprStructNew, struct_2,
      kExprGlobalSet, global.index,
      kExprLocalGet, 0,
    ])
    .exportFunc();

  let instance = builder.instantiate();
  assertEquals(10, instance.exports.main(10));
})();

(function PathBasedTypedOptimization() {
  print(arguments.callee.name);
  var builder = new WasmModuleBuilder();

  let super_struct = builder.addStruct([makeField(kWasmI32, true)]);
  let mid_struct = builder.addStruct(
      {fields: [makeField(kWasmI32, true), makeField(kWasmI32, true)],
       supertype: super_struct});
  let sub_struct = builder.addStruct(
      {fields: [makeField(kWasmI32, true), makeField(kWasmI32, true),
                makeField(kWasmI32, true)],
       supertype: mid_struct});

  let addToLocal = [kExprLocalGet, 1, kExprI32Add, kExprLocalSet, 1];

  builder.addFunction(
      "pathBasedTypes", makeSig([wasmRefNullType(super_struct)], [kWasmI32]))
    .addLocals(kWasmI32, 1)
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprRefTest, sub_struct,

      // These casts have to be preserved.
      kExprLocalGet, 0,
      kGCPrefix, kExprRefCast, mid_struct,
      kGCPrefix, kExprRefCast, sub_struct,
      kGCPrefix, kExprStructGet, sub_struct, 1,
      ...addToLocal,

      kExprIf, kWasmVoid,
        // Both these casts should be optimized away.
        kExprLocalGet, 0,
        kGCPrefix, kExprRefCast, mid_struct,
        kGCPrefix, kExprRefCast, sub_struct,
        kGCPrefix, kExprStructGet, sub_struct, 1,
        ...addToLocal,

        kExprBlock, kWasmRefNull, super_struct,
          kExprLocalGet, 0,
          // This should also get optimized away.
          kGCPrefix, kExprBrOnCastFail, 0b11, 0, super_struct,
              mid_struct,
          // So should this, despite being represented by a TypeGuard alias.
          kGCPrefix, kExprRefCast, sub_struct,
          kGCPrefix, kExprStructGet, sub_struct, 1,
          ...addToLocal,
          kExprLocalGet, 0,  // Due to the branch result type.
        kExprEnd,
        kExprDrop,
      kExprElse,
        // This (always trapping) cast should be optimized away.
        // (If the ref.test in the start block returns 0 the cast to sub_struct
        // in that block will already fail.)
        kExprLocalGet, 0,
        kGCPrefix, kExprRefCast, sub_struct,
        kGCPrefix, kExprStructGet, sub_struct, 1,
        ...addToLocal,
      kExprEnd,
      // This cast should be optimized away.
      kExprLocalGet, 0,
      kGCPrefix, kExprRefCast, sub_struct,
      kGCPrefix, kExprStructGet, sub_struct, 1,
      kExprLocalGet, 1, kExprI32Add
    ])
    .exportFunc();

  let wasm = builder.instantiate().exports;
  assertTraps(kTrapIllegalCast, () => wasm.pathBasedTypes(null));
})();

(function IndependentCastNullRefType() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let struct_super = builder.addStruct([makeField(kWasmI32, true)]);
  let struct_b = builder.addStruct(
      {fields: [makeField(kWasmI32, true)], supertype: struct_super});
  let struct_a = builder.addStruct(
      {fields: [makeField(kWasmI32, true), makeField(kWasmI32, true)],
       supertype: struct_super});

  let callee_sig = makeSig([wasmRefNullType(struct_a)], [kWasmI32]);
  let callee = builder.addFunction("callee", callee_sig)
    .addBody([
      // Cast from struct_a to struct_b via common base type struct_super.
      kExprLocalGet, 0,
      kGCPrefix, kExprRefCastNull, struct_super,
      kGCPrefix, kExprRefCastNull, struct_b, // annotated as 'ref null none'
      kExprRefIsNull,
    ]);

  builder.addFunction("main", kSig_i_i)
    .addLocals(wasmRefNullType(struct_a), 1)
    .addBody([
      kExprLocalGet, 0,
      kExprIf, kWasmVoid,
      kExprI32Const, 10,
      kExprI32Const, 100,
      kGCPrefix, kExprStructNew, struct_a,
      kExprLocalSet, 1,
      kExprEnd,
      kExprLocalGet, 1,
      kExprCallFunction, callee.index
    ]).exportFunc();

  let instance = builder.instantiate({});
  // main calls 'callee(null)'
  // -> (ref.is_null (ref.cast struct_b (ref.cast struct_super (local.get 0))))
  //    returns true.
  assertEquals(1, instance.exports.main(0));
  // main calls 'callee(struct.new struct_a)'
  // -> (ref.cast struct_b) traps.
  assertTraps(kTrapIllegalCast, () => instance.exports.main(1));
})();

(function StaticCastOfKnownNull() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let struct_super = builder.addStruct([makeField(kWasmI32, true)]);
  let struct_b = builder.addStruct(
      {fields: [makeField(kWasmI32, true)], supertype: struct_super});
  let struct_a = builder.addStruct(
      {fields: [makeField(kWasmI32, true), makeField(kWasmI32, true)],
       supertype: struct_super});

  let callee_sig = makeSig([wasmRefNullType(struct_super)], [kWasmI32]);
  let callee = builder.addFunction("callee", callee_sig)
    .addBody([
      kExprBlock, kWasmRefNull, struct_super,
      kExprLocalGet, 0,
      kExprBrOnNonNull, 0,
      // local.get 0 is known to be null until end of block.
      kExprLocalGet, 0,
      // This cast is a no-op and shold be optimized away.
      kGCPrefix, kExprRefCastNull, struct_b,
      kExprEnd,
      kExprRefIsNull,
    ]);

  builder.addFunction("main", kSig_i_v)
    .addBody([
      kExprRefNull, struct_a,
      kExprCallFunction, callee.index
    ]).exportFunc();

  let instance = builder.instantiate({});
  assertEquals(1, instance.exports.main());
})();

(function AssertNullAfterCastIncompatibleTypes() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let struct_super = builder.addStruct([makeField(kWasmI32, true)]);
  let struct_b = builder.addStruct(
      {fields: [makeField(kWasmI32, true)], supertype: struct_super});
  let struct_a = builder.addStruct(
      {fields: [makeField(kWasmI32, true), makeField(kWasmI32, true)],
       supertype: struct_super});
  let callee_sig = makeSig([wasmRefNullType(struct_super)], [kWasmI32]);

  builder.addFunction("mkStruct", makeSig([], [kWasmExternRef]))
    .addBody([kGCPrefix, kExprStructNewDefault, struct_a,
              kGCPrefix, kExprExternConvertAny])
    .exportFunc();

  let callee = builder.addFunction("callee", callee_sig)
    .addBody([
       kExprLocalGet, 0, kGCPrefix, kExprRefCast, struct_b,
       kExprRefAsNonNull,
       kGCPrefix, kExprStructGet, struct_b, 0]);

  builder.addFunction("main", makeSig([kWasmExternRef], [kWasmI32]))
    .addBody([kExprLocalGet, 0, kGCPrefix, kExprAnyConvertExtern,
              kGCPrefix, kExprRefCast, struct_a,
              kExprCallFunction, callee.index])
    .exportFunc();

  let instance = builder.instantiate({});
  assertTraps(kTrapIllegalCast,
              () => instance.exports.main(instance.exports.mkStruct()));
})();

(function StructGetMultipleNullChecks() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let struct = builder.addStruct([makeField(kWasmI32, true),
                                  makeField(kWasmI32, true)]);

  builder.addFunction("main",
                      makeSig([kWasmI32, wasmRefNullType(struct)], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kExprIf, kWasmI32,
        kExprLocalGet, 1,
        kGCPrefix, kExprStructGet, struct, 0,
        kExprLocalGet, 1,
        // The null check should be removed for this struct.
        kGCPrefix, kExprStructGet, struct, 1,
        kExprI32Add,
      kExprElse,
        kExprLocalGet, 1,
        kGCPrefix, kExprStructGet, struct, 0,
      kExprEnd,
      kExprLocalGet, 1,
      // The null check here could be removed if we compute type intersections.
      kGCPrefix, kExprStructGet, struct, 1,
      kExprI32Mul])
    .exportFunc();

  builder.instantiate({});
})();

(function StructSetMultipleNullChecks() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let struct = builder.addStruct([makeField(kWasmI32, true),
                                  makeField(kWasmI32, true)]);

  builder.addFunction("structSetMultiple",
                      makeSig([wasmRefNullType(struct)], []))
    .addBody([
      kExprLocalGet, 0,
      kExprI32Const, 42,
      kGCPrefix, kExprStructSet, struct, 0,
      kExprLocalGet, 0,
      kExprI32Const, 43,
      kGCPrefix, kExprStructSet, struct, 1,
    ])
    .exportFunc();

  let wasm = builder.instantiate({}).exports;
  assertTraps(kTrapNullDereference, () => wasm.structSetMultiple(null));
})();

(function ArrayLenMultipleNullChecks() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let array = builder.addArray(kWasmI32);

  builder.addFunction("arrayLenMultiple",
                      makeSig([wasmRefNullType(array)], [kWasmI32, kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprArrayLen,
      kExprLocalGet, 0,
      kGCPrefix, kExprArrayLen,
    ])
    .exportFunc();

  let wasm = builder.instantiate({}).exports;
  assertTraps(kTrapNullDereference, () => wasm.arrayLenMultiple(null));
})();

(function RedundantExternalizeInternalize() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let array = builder.addArray(kWasmI32);

  builder.addFunction('createArray',
      makeSig([kWasmI32], [kWasmExternRef]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprArrayNewFixed, array, 1,
      kGCPrefix, kExprExternConvertAny,
    ])
    .exportFunc();

  builder.addFunction('get', makeSig([kWasmExternRef, kWasmI32], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      // The following two operations are optimized away.
      kGCPrefix, kExprExternConvertAny,
      kGCPrefix, kExprAnyConvertExtern,
      //
      kGCPrefix, kExprRefCastNull, array,
      kExprLocalGet, 1,
      kGCPrefix, kExprArrayGet, array,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;

  let wasmArray = wasm.createArray(10);
  assertEquals(10, wasm.get(wasmArray, 0));
})();

(function RedundantIsNull() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let array = builder.addArray(kWasmI32);

  builder.addFunction('checkIsNullAfterNonNullCast',
      makeSig([kWasmExternRef], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprRefCast, kExternRefCode,
      kExprDrop,
      kExprLocalGet, 0,
      kExprRefIsNull,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;

  assertTraps(kTrapIllegalCast, () => wasm.checkIsNullAfterNonNullCast(null));
  assertEquals(0, wasm.checkIsNullAfterNonNullCast("not null"));
})();

(function RefTestUnrelated() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let struct = builder.addStruct([makeField(kWasmI32, true)]);
  let other = builder.addStruct([makeField(kWasmI64, true)]);

  builder.addFunction('refTestUnrelatedNull',
      makeSig([kWasmAnyRef], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprRefCastNull, other,
      kExprDrop,
      kExprLocalGet, 0,
      // This ref.test will only succeed if the input is null.
      kGCPrefix, kExprRefTestNull, struct,
    ])
    .exportFunc();

    builder.addFunction('refTestUnrelated',
    makeSig([kWasmAnyRef], [kWasmI32]))
  .addBody([
    kExprLocalGet, 0,
    kGCPrefix, kExprRefCastNull, other,
    kExprDrop,
    kExprLocalGet, 0,
    // This ref.test always returns 0.
    kGCPrefix, kExprRefTest, struct,
  ])
  .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;

  assertEquals(1, wasm.refTestUnrelatedNull(null));
  assertTraps(kTrapIllegalCast, () => wasm.refTestUnrelatedNull("not null"));
  assertEquals(0, wasm.refTestUnrelated(null));
  assertTraps(kTrapIllegalCast, () => wasm.refTestUnrelated("not null"));
})();

(function RefFuncIsNull() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  let fct = builder.addFunction('dummy', makeSig([], []))
      .addBody([]).exportFunc();

  builder.addFunction('refFuncIsNull',
      makeSig([], [kWasmI32]))
    .addLocals(kWasmFuncRef, 1)
    .addBody([
      kExprRefFunc, fct.index,
      kExprLocalSet, 0,
      kExprLocalGet, 0,
      kExprRefIsNull,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;

  assertEquals(0, wasm.refFuncIsNull());
})();


(function ArrayNewRefTest() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let array_base = builder.addArray(kWasmI32);
  let array_sub = builder.addArray(kWasmI32, {supertype: array_base});
  let array_other = builder.addArray(kWasmI64);

  builder.addFunction('arrayNewRefTest',
      makeSig([], [kWasmI32, kWasmI32, kWasmI32]))
    .addLocals(kWasmAnyRef, 1)
    .addBody([
      kExprI32Const, 42,
      kGCPrefix, kExprArrayNewFixed, array_sub, 1,
      kExprLocalSet, 0,
      // All these checks can be statically inferred.
      kExprLocalGet, 0, kGCPrefix, kExprRefTest, array_base,
      kExprLocalGet, 0, kGCPrefix, kExprRefTest, array_sub,
      kExprLocalGet, 0, kGCPrefix, kExprRefTest, array_other,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;

  assertEquals([1, 1, 0], wasm.arrayNewRefTest());
})();

(function TypePropagationPhi() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let array_base = builder.addArray(kWasmI32);
  let array_sub = builder.addArray(kWasmI32, {supertype: array_base});

  builder.addFunction('typePhi',
      makeSig([kWasmI32], [kWasmI32]))
    .addLocals(kWasmArrayRef, 1)
    .addBody([
      kExprLocalGet, 0,
      kExprIf, kArrayRefCode,
        kExprLocalGet, 0,
        kGCPrefix, kExprArrayNewFixed, array_base, 1,
      kExprElse,
        kExprLocalGet, 0,
        kGCPrefix, kExprArrayNewFixed, array_sub, 1,
      kExprEnd,
      // While the two inputs to the phi have different types (ref $array_base)
      // and (ref $array_sub), they both share the information of being not
      // null, so the ref.is_null can be optimized away. Due to escape analysis,
      // the whole function can be simplified to just returning 0.
      kExprRefIsNull,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;

  assertEquals(0, wasm.typePhi(0));
  assertEquals(0, wasm.typePhi(1));
})();

(function TypePropagationLoopPhiOptimizable() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  let struct_base = builder.addStruct([makeField(kWasmI32, true)]);
  let struct_sub = builder.addStruct(
      {fields: [makeField(kWasmI32, true)], supertype: struct_base});

  // This function counts all the structs stored in local[1] which are of type
  // struct_sub (which in this case are all the values).
  builder.addFunction('loopPhiOptimizable',
      makeSig([kWasmI32], [kWasmI32]))
    .addLocals(kWasmAnyRef, 1) // local with changing type
    .addLocals(kWasmI32, 1)    // result
    .addBody([
      kGCPrefix, kExprStructNewDefault, struct_sub,
      kExprLocalSet, 1,
      kExprLoop, kWasmVoid,
        // result += ref.test (local.get 1)
        kExprLocalGet, 1,
        kGCPrefix, kExprRefTest, struct_sub,
        kExprLocalGet, 2,
        kExprI32Add,
        kExprLocalSet, 2,
        // local[1] = new struct_sub
        kGCPrefix, kExprStructNewDefault, struct_sub,
        kExprLocalSet, 1, // This will cause a loop phi.
        // if (--(local.get 0)) continue;
        kExprLocalGet, 0,
        kExprI32Const, 1,
        kExprI32Sub,
        kExprLocalTee, 0,
        kExprBrIf, 0,
      kExprEnd,
      kExprLocalGet, 2,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;

  assertEquals(1, wasm.loopPhiOptimizable(1));
  assertEquals(2, wasm.loopPhiOptimizable(2));
  assertEquals(20, wasm.loopPhiOptimizable(20));
})();

(function TypePropagationLoopPhiCheckRequired() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  let struct_base = builder.addStruct([makeField(kWasmI32, true)]);
  let struct_sub = builder.addStruct(
      {fields: [makeField(kWasmI32, true)], supertype: struct_base});

  // This function counts all the structs stored in local[1] which are of type
  // struct_sub (which in this case is only the first).
  builder.addFunction('loopPhiCheckRequired',
      makeSig([kWasmI32], [kWasmI32]))
    .addLocals(kWasmAnyRef, 1) // local with changing type
    .addLocals(kWasmI32, 1)    // result
    .addBody([
      kGCPrefix, kExprStructNewDefault, struct_sub,
      kExprLocalSet, 1,
      kExprLoop, kWasmVoid,
        // result += ref.test (local.get 1)
        kExprLocalGet, 1,
        kGCPrefix, kExprRefTest, struct_sub,
        kExprLocalGet, 2,
        kExprI32Add,
        kExprLocalSet, 2,
        // local[1] = new struct_base
        kGCPrefix, kExprStructNewDefault, struct_base,
        kExprLocalSet, 1, // This will cause a loop phi.
        // if (--(local.get 0)) continue;
        kExprLocalGet, 0,
        kExprI32Const, 1,
        kExprI32Sub,
        kExprLocalTee, 0,
        kExprBrIf, 0,
      kExprEnd,
      kExprLocalGet, 2,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;

  assertEquals(1, wasm.loopPhiCheckRequired(1));
  assertEquals(1, wasm.loopPhiCheckRequired(2));
  assertEquals(1, wasm.loopPhiCheckRequired(20));
})();

(function TypePropagationLoopPhiCheckRequiredUnrelated() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  // Differently to the test above, here the two types merged in the loop phi
  // are not in a subtype hierarchy, meaning that the loop phi needs to merge
  // them to a more generic ref struct.
  let struct_a = builder.addStruct([makeField(kWasmI32, true)]);
  let struct_b = builder.addStruct([makeField(kWasmI64, true)]);

  // This function counts all the structs stored in local[1] which are of type
  // struct_a (which in this case is only the first).
  builder.addFunction('loopPhiCheckRequiredUnrelated',
      makeSig([kWasmI32], [kWasmI32]))
    .addLocals(kWasmAnyRef, 1) // local with changing type
    .addLocals(kWasmI32, 1)    // result
    .addBody([
      kGCPrefix, kExprStructNewDefault, struct_a,
      kExprLocalSet, 1,
      kExprLoop, kWasmVoid,
        // result += ref.test (local.get 1)
        kExprLocalGet, 1,
        kGCPrefix, kExprRefTest, struct_a,
        kExprLocalGet, 2,
        kExprI32Add,
        kExprLocalSet, 2,
        // local[1] = new struct_base
        kGCPrefix, kExprStructNewDefault, struct_b,
        kExprLocalSet, 1, // This will cause a loop phi.
        // if (--(local.get 0)) continue;
        kExprLocalGet, 0,
        kExprI32Const, 1,
        kExprI32Sub,
        kExprLocalTee, 0,
        kExprBrIf, 0,
      kExprEnd,
      kExprLocalGet, 2,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;

  assertEquals(1, wasm.loopPhiCheckRequiredUnrelated(1));
  assertEquals(1, wasm.loopPhiCheckRequiredUnrelated(2));
  assertEquals(1, wasm.loopPhiCheckRequiredUnrelated(20));
})();

(function TypePropagationCallRef() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  let struct = builder.addStruct([makeField(kWasmI32, true)]);
  let sig = builder.addType(makeSig([kWasmI32], [wasmRefNullType(struct)]));

  builder.addFunction('callee', sig)
  .addBody([
    // local.get[0] ? null : new struct();
    kExprLocalGet, 0,
    kExprIf, kWasmVoid,
      kExprRefNull, struct,
      kExprReturn,
    kExprEnd,
    kGCPrefix, kExprStructNewDefault, struct,
  ])
  .exportFunc();

  builder.addFunction('callTypedWasm',
      makeSig([kWasmI32, wasmRefType(sig)], []))
    .addLocals(kWasmAnyRef, 1)
    .addBody([
      kExprLocalGet, 0,
      kExprLocalGet, 1,
      kExprCallRef, sig,
      kExprLocalSet, 2,
      kExprLocalGet, 2,
      // Can be optimized away based on the signature of the callee.
      kGCPrefix, kExprRefCastNull, kStructRefCode,
      // Can be converted into a check for not null.
      kGCPrefix, kExprRefCast, struct,
      kExprDrop,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;

  wasm.callTypedWasm(0, wasm.callee);
  assertTraps(kTrapIllegalCast, () => wasm.callTypedWasm(1, wasm.callee));
})();

(function TypePropagationDeadBranch() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  let struct = builder.addStruct([makeField(kWasmI32, true)]);

  builder.addFunction('deadBranch',
      makeSig([kWasmI32, kWasmStructRef], [kWasmI32]))
    .addLocals(kWasmAnyRef, 1)
    .addBody([
      kExprLocalGet, 1,
      kExprLocalSet, 2,
      kExprLocalGet, 0,
      kExprIf, kWasmVoid,
        kExprLocalGet, 2,
        // This cast always traps -> dead branch.
        kGCPrefix, kExprRefCast, kArrayRefCode,
        kExprDrop,
      kExprElse,
        kExprLocalGet, 2,
        kGCPrefix, kExprRefCast, struct,
        kExprDrop,
      kExprEnd,
      kExprLocalGet, 2,
      // This is the same cast as in the else branch. As the end of the true
      // branch is unreachable, this cast can be safely eliminated.
      kGCPrefix, kExprRefCast, struct,
      kGCPrefix, kExprStructGet, struct, 0,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;
  assertTraps(kTrapIllegalCast, () => wasm.deadBranch(0, null));
})();

(function TypePropagationDeadByRefTestTrue() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  let struct = builder.addStruct([makeField(kWasmI32, true)]);

  builder.addFunction('deadBranchBasedOnRefTestTrue',
      makeSig([kWasmStructRef], [kWasmI32]))
    .addLocals(kWasmAnyRef, 1)
    .addBody([
      kExprLocalGet, 0,
      kExprLocalSet, 1,
      kExprLocalGet, 1,
      // This test always succeeds, the true branch is always taken.
      kGCPrefix, kExprRefTestNull, kStructRefCode,
      kExprIf, kWasmVoid,
        kExprLocalGet, 1,
        kGCPrefix, kExprRefCast, struct,
        kExprDrop,
      kExprEnd,
      kExprLocalGet, 1,
      // This is the same cast as in the true branch. As the true branch is
      // guaranteed to be taken, the cast can be eliminated.
      kGCPrefix, kExprRefCast, struct,
      kGCPrefix, kExprStructGet, struct, 0,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;
  assertTraps(kTrapIllegalCast, () => wasm.deadBranchBasedOnRefTestTrue(null));
})();

(function TypePropagationDeadByRefTestFalse() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  let struct = builder.addStruct([makeField(kWasmI32, true)]);

  builder.addFunction('deadBranchBasedOnRefTestFalse',
      makeSig([kWasmStructRef], [kWasmI32]))
    .addLocals(kWasmAnyRef, 1)
    .addBody([
      kExprLocalGet, 0,
      kExprLocalSet, 1,
      kExprLocalGet, 1,
      // This test is always false, the else branch is always taken.
      kGCPrefix, kExprRefTest, kArrayRefCode,
      kExprIf, kWasmVoid,
      kExprElse,
        kExprLocalGet, 1,
        kGCPrefix, kExprRefCast, struct,
        kExprDrop,
      kExprEnd,
      kExprLocalGet, 1,
      // This is the same cast as in the else branch. As the else branch is
      // guaranteed to be taken, the cast can be eliminated.
      kGCPrefix, kExprRefCast, struct,
      kGCPrefix, kExprStructGet, struct, 0,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;
  assertTraps(kTrapIllegalCast, () => wasm.deadBranchBasedOnRefTestFalse(null));
})();

(function TypePropagationDeadByIsNull() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  let struct = builder.addStruct([makeField(kWasmI32, true)]);

  builder.addFunction('deadBranchBasedOnIsNull',
      makeSig([wasmRefType(kWasmAnyRef)], [kWasmI32]))
    .addLocals(kWasmAnyRef, 1)
    .addBody([
      kExprLocalGet, 0,
      kExprLocalSet, 1,
      kExprLocalGet, 1,
      // This is always false, the else branch is always taken.
      kExprRefIsNull,
      kExprIf, kWasmVoid,
      kExprElse,
        kExprLocalGet, 1,
        kGCPrefix, kExprRefCast, struct,
        kExprDrop,
      kExprEnd,
      kExprLocalGet, 1,
      // This is the same cast as in the else branch. As the true branch is
      // never taken, the cast can be eliminated.
      kGCPrefix, kExprRefCast, struct,
      kGCPrefix, kExprStructGet, struct, 0,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;
  assertTraps(kTrapIllegalCast, () => wasm.deadBranchBasedOnIsNull({}));
})();

(function TypePropagationBrOnCastFailNotNull() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();

  let s0 = builder.addStruct([makeField(kWasmI32, true)]);
  let s1 = builder.addStruct(
      {fields: [makeField(kWasmI32, true)], supertype: s0});
  let s2 = builder.addStruct(
      {fields: [makeField(kWasmI32, true)], supertype: s0});

  builder.addFunction('brOnCastFailNotNull',
      makeSig([wasmRefNullType(s0)], [kWasmI32]))
    .addBody([
      kExprBlock, kWasmRef, s0,
        kExprLocalGet, 0,
        // Branch if not (ref null $s1); on the fail branch, null is excluded so
        // the value is refined to non-null (ref $s0).
        kGCPrefix, kExprBrOnCastFail, 0b11, 0, s0, s1,
        kExprDrop,
        kExprI32Const, 0,
        kExprReturn,
      kExprEnd,
      kGCPrefix, kExprRefTest, s2,
    ])
    .exportFunc();

  let instance = builder.instantiate({});
  let wasm = instance.exports;
  assertEquals(0, wasm.brOnCastFailNotNull(null));
})();

(function TypePropagationI31() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let boxedInt = builder.addStruct([makeField(kWasmI32, false)]);
  let arrayB = builder.addArray(kWasmI32);
  let sigII_I = makeSig([kWasmI32, kWasmI32], [kWasmI32]);

  // Produces (ref null exact $boxedInt)|i31:
  //   param0 == 0 -> i31(param1), param0 == 1 -> $boxedInt(param1), else -> null.
  let makeNullableStructOrI31 = [
    kExprLocalGet, 0,
    kExprIf, kEqRefCode,
      kExprLocalGet, 0, kExprI32Const, 1, kExprI32Eq,
      kExprIf, kEqRefCode,
        kExprLocalGet, 1, kGCPrefix, kExprStructNew, boxedInt,
      kExprElse,
        kExprRefNull, boxedInt,
      kExprEnd,
    kExprElse,
      kExprLocalGet, 1, kGCPrefix, kExprRefI31,
    kExprEnd,
  ];

  let castAndGetI31 = [
    kExprLocalGet, 2,
    kGCPrefix, kExprRefCast, kI31RefCode,
    kGCPrefix, kExprI31GetS,
  ];
  let castAndGetStruct = [
    kExprLocalGet, 2,
    kGCPrefix, kExprRefCast, boxedInt,
    kGCPrefix, kExprStructGet, boxedInt, 0,
  ];

  function addRefTestUnbox(name, makeInput, testOp, trueBranch, falseBranch) {
    builder.addFunction(name, sigII_I)
      .addLocals(kWasmEqRef, 1)
      .addBody([
        ...makeInput,
        kExprLocalTee, 2,
        ...testOp,
        kExprIf, kWasmI32, ...trueBranch, kExprElse, ...falseBranch, kExprEnd,
      ])
      .exportFunc();
  }

  // Nullable (ref null exact $boxedInt)|i31 with ref.test (ref i31),
  // ref.test (ref null $boxedInt), and ref.test (ref $boxedInt).
  addRefTestUnbox('unboxNullableRefTestI31', makeNullableStructOrI31,
      [kGCPrefix, kExprRefTest, kI31RefCode], castAndGetI31, castAndGetStruct);
  addRefTestUnbox('unboxNullableRefTestNullStructFirst',
      makeNullableStructOrI31, [kGCPrefix, kExprRefTestNull, boxedInt],
      castAndGetStruct, castAndGetI31);
  addRefTestUnbox('unboxNullableRefTestNonNullStructFirst',
      makeNullableStructOrI31, [kGCPrefix, kExprRefTest, boxedInt],
      castAndGetStruct, castAndGetI31);

  // Nullable (ref null exact $boxedInt)|i31 with br_on_cast_fail (ref null $boxedInt):
  // failure branch strips both null and $boxedInt, leaving non-nullable (ref i31).
  builder.addFunction('unboxNullableBrOnCastFail', sigII_I)
    .addBody([
      kExprBlock, kEqRefCode,
        ...makeNullableStructOrI31,
        kGCPrefix, kExprBrOnCastFail, 0b11, 0, kEqRefCode, boxedInt,
        kGCPrefix, kExprStructGet, boxedInt, 0,
        kExprReturn,
      kExprEnd,
      kGCPrefix, kExprRefCast, kI31RefCode,
      kGCPrefix, kExprI31GetS,
    ])
    .exportFunc();

  // Loop-carried Phi starting as (ref i31) and widening to
  // (ref exact $boxedInt)|i31 across the backedge.
  builder.addFunction('unboxLoopStructOrI31', sigII_I)
    .addLocals(kWasmEqRef, 1)
    .addLocals(kWasmI32, 1)
    .addBody([
      kExprLocalGet, 1, kGCPrefix, kExprRefI31, kExprLocalSet, 2,
      kExprLoop, kWasmVoid,
        kExprLocalGet, 2, kGCPrefix, kExprRefTest, kI31RefCode,
        kExprIf, kWasmI32,
          ...castAndGetI31,
        kExprElse,
          ...castAndGetStruct,
        kExprEnd,
        kExprI32Const, 10, kExprI32Add, kExprLocalTee, 3,
        kGCPrefix, kExprStructNew, boxedInt, kExprLocalSet, 2,
        kExprLocalGet, 0, kExprI32Const, 1, kExprI32Sub, kExprLocalTee, 0,
        kExprBrIf, 0,
      kExprEnd,
      kExprLocalGet, 3,
    ])
    .exportFunc();

  // Union of disjoint non-i31 heap types: (ref $boxedInt) | (ref $arrayB) ->
  // (ref eq)\i31.
  let makeStructOrArray = [
    kExprLocalGet, 0,
    kExprIf, kEqRefCode,
      kExprLocalGet, 1, kGCPrefix, kExprStructNew, boxedInt,
    kExprElse,
      kExprLocalGet, 1, kGCPrefix, kExprArrayNewFixed, arrayB, 1,
    kExprEnd,
  ];
  addRefTestUnbox('disjointNonNull', makeStructOrArray,
      [kGCPrefix, kExprRefTest, kI31RefCode], wasmI32Const(-1),
      castAndGetStruct);

  // If an i31ref (widened statically to eqref so the decoder does not fold
  // the checks) fails ref.test (ref i31), its type is narrowed to
  // (ref null none), so ref.is_null folds to 1 and non-nullable ref.test
  // folds to 0.
  builder.addFunction('i31OrNull', makeSig([kWasmI31Ref], [kWasmI32]))
    .addLocals(kWasmEqRef, 1)
    .addBody([
      kExprLocalGet, 0, kExprLocalTee, 1,
      kGCPrefix, kExprRefTest, kI31RefCode,
      kExprIf, kWasmI32,
        kExprLocalGet, 1, kGCPrefix, kExprRefCast, kI31RefCode,
        kGCPrefix, kExprI31GetS,
      kExprElse,
        kExprLocalGet, 1, kExprRefIsNull,
        kExprLocalGet, 1, kGCPrefix, kExprRefTest, boxedInt,
        kExprI32Sub,
      kExprEnd,
    ])
    .exportFunc();

  let wasm = builder.instantiate({}).exports;
  for (let fn of [
         wasm.unboxNullableRefTestI31,
         wasm.unboxNullableRefTestNullStructFirst,
         wasm.unboxNullableRefTestNonNullStructFirst,
       ]) {
    assertEquals(99, fn(0, 99));
    assertEquals(99, fn(1, 99));
    assertTraps(kTrapIllegalCast, () => fn(2, 99));
  }
  assertEquals(99, wasm.unboxNullableBrOnCastFail(0, 99));
  assertEquals(99, wasm.unboxNullableBrOnCastFail(1, 99));
  assertTraps(kTrapNullDereference, () => wasm.unboxNullableBrOnCastFail(2, 99));
  assertEquals(15, wasm.unboxLoopStructOrI31(1, 5));
  assertEquals(35, wasm.unboxLoopStructOrI31(3, 5));
  assertEquals(77, wasm.disjointNonNull(1, 77));
  assertTraps(kTrapIllegalCast, () => wasm.disjointNonNull(0, 77));
  assertEquals(123, wasm.i31OrNull(123));
  assertEquals(1, wasm.i31OrNull(null));
})();

(function DiamondMergePhiRefTestFolding() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let boxI32 = builder.addStruct({
    fields: [makeField(kWasmI32, false)],
    is_final: false,
  });
  let subBox = builder.addStruct({
    fields: [makeField(kWasmI32, false), makeField(kWasmI32, false)],
    supertype: boxI32,
    is_final: true,
  });
  let otherBox = builder.addStruct({
    fields: [makeField(kWasmI64, false)],
    is_final: true,
  });
  let intArr = builder.addArray(kWasmI32, {mutable: false});

  builder.addFunction('makeBox', makeSig([kWasmI32], [wasmRefType(boxI32)]))
    .addBody([kExprLocalGet, 0, kGCPrefix, kExprStructNew, boxI32])
    .exportFunc();

  // 1. Non-boolean diamond condition (`param0 & 4`) with both direct and
  // inverted `ref.test` outcomes (must normalize to canonical {0, 1}).
  builder.addFunction('diamondRefTestNormalizedBool',
                      makeSig([kWasmI32, kWasmI32], [kWasmI32]))
    .addLocals(kWasmEqRef, 1)
    .addBody([
      kExprLocalGet, 0, kExprI32Const, 4, kExprI32And,
      kExprIf, kEqRefCode,
        kExprLocalGet, 1, kGCPrefix, kExprRefI31,
      kExprElse,
        kExprLocalGet, 1, kGCPrefix, kExprStructNew, boxI32,
      kExprEnd,
      kExprLocalTee, 2,
      kGCPrefix, kExprRefTest, kI31RefCode,
      kExprI32Const, 10, kExprI32Mul,
      kExprLocalGet, 2,
      kGCPrefix, kExprRefTest, boxI32,
      kExprI32Add,
    ])
    .exportFunc();

  // 2. Loop-revisit invalidation: on pass 1 of the loop, `a` is `(ref i31)`
  // and `b` is `(ref exact $boxI32)`, so `Phi(a, b)` is recorded in
  // `diamond_phis_`. Swapping `a` and `b` before the backedge widens both to
  // `(ref exact $boxI32)|i31` on pass 2 (`input0_type == input1_type`), skipping
  // `TryRecordDiamondPhi` and verifying that `diamond_phis_.erase` clears the
  // stale pass-1 entry.
  builder.addFunction('diamondRefTestLoopRevisit',
                      makeSig([kWasmI32, kWasmI32], [kWasmI32]))
    .addLocals(kWasmEqRef, 3)  // 2: a, 3: b, 4: tmp
    .addLocals(kWasmI32, 2)    // 5: i, 6: sum
    .addBody([
      kExprI32Const, 0, kGCPrefix, kExprRefI31,
      kExprLocalSet, 2,
      kExprI32Const, 1, kGCPrefix, kExprStructNew, boxI32,
      kExprLocalSet, 3,
      kExprLoop, kWasmVoid,
        kExprLocalGet, 0,
        kExprIf, kEqRefCode,
          kExprLocalGet, 2,
        kExprElse,
          kExprLocalGet, 3,
        kExprEnd,
        kGCPrefix, kExprRefTest, kI31RefCode,
        kExprLocalGet, 6, kExprI32Add,
        kExprLocalSet, 6,
        kExprLocalGet, 2, kExprLocalSet, 4,
        kExprLocalGet, 3, kExprLocalSet, 2,
        kExprLocalGet, 4, kExprLocalSet, 3,
        kExprLocalGet, 5, kExprI32Const, 1, kExprI32Add,
        kExprLocalTee, 5,
        kExprLocalGet, 1, kExprI32LtS,
        kExprBrIf, 0,
      kExprEnd,
      kExprLocalGet, 6,
    ])
    .exportFunc();

  // 3. Negative test: arm is non-final `$boxI32` while check tests `$subBox`.
  // Outcome on the `$boxI32` arm is unknown at compile time (must NOT fold).
  builder.addFunction('diamondRefTestSubtypeNegative',
                      makeSig([kWasmI32, kWasmI32], [kWasmI32]))
    .addLocals(kWasmEqRef, 1)
    .addBody([
      kExprLocalGet, 1,
      kExprIf, kEqRefCode,
        kExprI32Const, 1, kExprI32Const, 2, kGCPrefix, kExprStructNew, subBox,
      kExprElse,
        kExprI32Const, 1, kGCPrefix, kExprStructNew, boxI32,
      kExprEnd,
      kExprLocalSet, 2,
      kExprLocalGet, 0,
      kExprIf, kEqRefCode,
        kExprLocalGet, 2,
      kExprElse,
        kExprI32Const, 0, kGCPrefix, kExprRefI31,
      kExprEnd,
      kGCPrefix, kExprRefTest, subBox,
    ])
    .exportFunc();

  // 4. `ResolveAliases` + post-merge `current_type` narrowing:
  // `Phi((ref null $boxI32), (ref i31))` -> `ref.as_non_null` -> `ref.test $boxI32`.
  builder.addFunction('diamondResolveAliasesAndNarrowing',
                      makeSig([kWasmI32, wasmRefNullType(boxI32)], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kExprIf, kEqRefCode,
        kExprLocalGet, 1,
      kExprElse,
        kExprI32Const, 0, kGCPrefix, kExprRefI31,
      kExprEnd,
      kExprRefAsNonNull,
      kGCPrefix, kExprRefTest, boxI32,
    ])
    .exportFunc();

  // 5. Nullable target negative case: `Phi((ref null $boxI32), (ref i31))`
  // tested with `ref.test (ref null i31)` must NOT fold to `!p0` because `null`
  // from arm 0 also satisfies `(ref null i31)`.
  builder.addFunction('diamondNullableTargetNegative',
                      makeSig([kWasmI32, wasmRefNullType(boxI32)], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kExprIf, kEqRefCode,
        kExprLocalGet, 1,
      kExprElse,
        kExprI32Const, 0, kGCPrefix, kExprRefI31,
      kExprEnd,
      kGCPrefix, kExprRefTestNull, kI31RefCode,
    ])
    .exportFunc();

  // 6. Nullable diamond (`Phi((ref exact $boxI32), nullref)`): `ref.test
  // $boxI32` folds to `p0 != 0` before the `IsNull` fallback.
  builder.addFunction('diamondNullableRefTest',
                      makeSig([kWasmI32, kWasmI32], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kExprIf, kEqRefCode,
        kExprLocalGet, 1, kGCPrefix, kExprStructNew, boxI32,
      kExprElse,
        kExprRefNull, boxI32,
      kExprEnd,
      kGCPrefix, kExprRefTest, boxI32,
    ])
    .exportFunc();

  // 7. Non-diamond 2-predecessor merge dominated by `Branch(p0)` where the
  // second predecessor is reachable from both `p0 && !p1` and `!p0`. Must NOT
  // fold `ref.test i31` to `p0 != 0` (exercises `IsDominatedBy`).
  builder.addFunction('nonDiamondTwoPredMerge',
                      makeSig([kWasmI32, kWasmI32], [kWasmI32]))
    .addBody([
      kExprBlock, kEqRefCode,
        kExprLocalGet, 0,
        kExprIf, kWasmVoid,
          kExprLocalGet, 1,
          kExprIf, kWasmVoid,
            kExprI32Const, 0, kGCPrefix, kExprRefI31,
            kExprBr, 2,
          kExprEnd,
        kExprEnd,
        kExprI32Const, 1, kGCPrefix, kExprStructNew, boxI32,
      kExprEnd,
      kGCPrefix, kExprRefTest, kI31RefCode,
    ])
    .exportFunc();

  // 8. Disjoint struct diamond (`Phi($boxI32, $otherBox)`) with `else`-arm
  // cast to `$otherBox` (exercises `RefineDiamondPhiOnBranch`).
  builder.addFunction('diamondBranchRefineElseCast',
                      makeSig([kWasmI32, kWasmI32], [kWasmI32]))
    .addLocals(kWasmStructRef, 1)
    .addBody([
      kExprLocalGet, 0,
      kExprIf, kStructRefCode,
        kExprLocalGet, 1, kGCPrefix, kExprStructNew, boxI32,
      kExprElse,
        kExprI64Const, 7, kGCPrefix, kExprStructNew, otherBox,
      kExprEnd,
      kExprLocalTee, 2,
      kGCPrefix, kExprRefTest, boxI32,
      kExprIf, kWasmI32,
        kExprLocalGet, 2, kGCPrefix, kExprRefCast, boxI32,
        kGCPrefix, kExprStructGet, boxI32, 0,
      kExprElse,
        kExprLocalGet, 2, kGCPrefix, kExprRefCast, otherBox,
        kGCPrefix, kExprStructGet, otherBox, 0,
        kExprI32ConvertI64,
      kExprEnd,
    ])
    .exportFunc();

  // 9. Post-merge narrowing makes one arm uninhabited (`$intArr` after
  // `ref.cast structref`), folding `ref.test $boxI32` directly to constant 1.
  builder.addFunction('diamondSingleSurvivingArm',
                      makeSig([kWasmI32], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kExprIf, kEqRefCode,
        kExprI32Const, 1, kGCPrefix, kExprStructNew, boxI32,
      kExprElse,
        kExprI32Const, 2, kGCPrefix, kExprArrayNewDefault, intArr,
      kExprEnd,
      kGCPrefix, kExprRefCast, kStructRefCode,
      kGCPrefix, kExprRefTest, boxI32,
    ])
    .exportFunc();

  // 10. Diamond inside a loop whose condition (`i & 1`) changes with every
  // iteration: the folded `ref.test i31` must follow the condition of the
  // current iteration.
  builder.addFunction('diamondInLoopVariantCondition',
                      makeSig([kWasmI32], [kWasmI32]))
    .addLocals(kWasmI32, 2)  // 1: i, 2: number of i31 values
    .addBody([
      kExprLoop, kWasmVoid,
        kExprLocalGet, 1, kExprI32Const, 1, kExprI32And,
        kExprIf, kEqRefCode,
          kExprI32Const, 0, kGCPrefix, kExprRefI31,
        kExprElse,
          kExprLocalGet, 1, kGCPrefix, kExprStructNew, boxI32,
        kExprEnd,
        kGCPrefix, kExprRefTest, kI31RefCode,
        kExprLocalGet, 2, kExprI32Add, kExprLocalSet, 2,
        kExprLocalGet, 1, kExprI32Const, 1, kExprI32Add, kExprLocalTee, 1,
        kExprLocalGet, 0, kExprI32LtS,
        kExprBrIf, 0,
      kExprEnd,
      kExprLocalGet, 2,
    ])
    .exportFunc();

  // 11. Nullable diamond (`Phi((ref exact $boxI32), nullref)`) tested against
  // a type that only null satisfies: `ref.test nullref` folds to `p0 == 0`
  // before the `IsNull` fallback.
  builder.addFunction('diamondNullableRefTestNull',
                      makeSig([kWasmI32, kWasmI32], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kExprIf, kEqRefCode,
        kExprLocalGet, 1, kGCPrefix, kExprStructNew, boxI32,
      kExprElse,
        kExprRefNull, boxI32,
      kExprEnd,
      kGCPrefix, kExprRefTestNull, kNullRefCode,
    ])
    .exportFunc();

  let wasm = builder.instantiate({}).exports;
  let box = wasm.makeBox(5);
  assertEquals(10, wasm.diamondRefTestNormalizedBool(4, 99));
  assertEquals(10, wasm.diamondRefTestNormalizedBool(0xff, 99));
  assertEquals(1, wasm.diamondRefTestNormalizedBool(0, 99));
  assertEquals(1, wasm.diamondRefTestNormalizedBool(3, 99));

  // Alternating i31 and $boxI32 over 4 iterations yields 2 for either branch.
  assertEquals(2, wasm.diamondRefTestLoopRevisit(1, 4));
  assertEquals(2, wasm.diamondRefTestLoopRevisit(0, 4));

  assertEquals(1, wasm.diamondRefTestSubtypeNegative(1, 1));
  assertEquals(0, wasm.diamondRefTestSubtypeNegative(1, 0));
  assertEquals(0, wasm.diamondRefTestSubtypeNegative(0, 1));

  assertEquals(1, wasm.diamondResolveAliasesAndNarrowing(1, box));
  assertEquals(0, wasm.diamondResolveAliasesAndNarrowing(0, null));
  assertTraps(kTrapNullDereference,
              () => wasm.diamondResolveAliasesAndNarrowing(1, null));

  assertEquals(1, wasm.diamondNullableTargetNegative(1, null));
  assertEquals(0, wasm.diamondNullableTargetNegative(1, box));
  assertEquals(1, wasm.diamondNullableTargetNegative(0, box));

  assertEquals(1, wasm.diamondNullableRefTest(1, 42));
  assertEquals(0, wasm.diamondNullableRefTest(0, 42));

  assertEquals(1, wasm.nonDiamondTwoPredMerge(1, 1));
  assertEquals(0, wasm.nonDiamondTwoPredMerge(1, 0));
  assertEquals(0, wasm.nonDiamondTwoPredMerge(0, 1));
  assertEquals(0, wasm.nonDiamondTwoPredMerge(0, 0));

  assertEquals(42, wasm.diamondBranchRefineElseCast(1, 42));
  assertEquals(7, wasm.diamondBranchRefineElseCast(0, 42));

  assertEquals(1, wasm.diamondSingleSurvivingArm(1));
  assertTraps(kTrapIllegalCast, () => wasm.diamondSingleSurvivingArm(0));

  assertEquals(0, wasm.diamondInLoopVariantCondition(1));
  assertEquals(1, wasm.diamondInLoopVariantCondition(2));
  assertEquals(5, wasm.diamondInLoopVariantCondition(10));
  assertEquals(5, wasm.diamondInLoopVariantCondition(11));

  assertEquals(0, wasm.diamondNullableRefTestNull(1, 42));
  assertEquals(1, wasm.diamondNullableRefTestNull(0, 42));
})();

(function AllocatedImmutableSubtypeField() {
  print(arguments.callee.name);
  let builder = new WasmModuleBuilder();
  let superBox = builder.addStruct({
    fields: [makeField(kWasmI32, false), makeField(kWasmI8, false)],
    is_final: false,
  });
  let subBox = builder.addStruct({
    fields: [makeField(kWasmI32, false), makeField(kWasmI8, false),
             makeField(kWasmI32, true)],
    supertype: superBox,
    is_final: true,
  });
  let escape = builder.addImport('m', 'escape', makeSig([kWasmAnyRef], []));

  builder.addFunction('subtypeReadAcrossCall', kSig_i_i)
    .addLocals(wasmRefType(subBox), 1)
    .addBody([
      kExprLocalGet, 0, kExprI32Const, 0, kExprI32Const, 1,
      kGCPrefix, kExprStructNew, subBox,
      kExprLocalTee, 1, kExprCallFunction, escape,
      kExprLocalGet, 1, kGCPrefix, kExprStructGet, superBox, 0,
    ]).exportFunc();

  // Packed i8 immutable field read through supertype must still truncate.
  builder.addFunction('packedI8', makeSig([kWasmI32], [kWasmI32, kWasmI32]))
    .addLocals(wasmRefType(subBox), 1)
    .addBody([
      kExprI32Const, 0, kExprLocalGet, 0, kExprI32Const, 0,
      kGCPrefix, kExprStructNew, subBox, kExprLocalTee, 1,
      kGCPrefix, kExprStructGetS, superBox, 1,
      kExprLocalGet, 1, kGCPrefix, kExprStructGetU, superBox, 1,
    ]).exportFunc();

  // Backedge mutation triggers a WLE loop revisit over `struct.new subBox`.
  builder.addFunction('loopRevisit', kSig_i_i)
    .addLocals(wasmRefType(subBox), 1)
    .addLocals(kWasmI32, 1)
    .addBody([
      kGCPrefix, kExprStructNewDefault, subBox, kExprLocalSet, 1,
      kExprLoop, kWasmVoid,
        kExprLocalGet, 2, kExprLocalGet, 0, kExprI32Const, 0, kExprI32Const, 0,
        kGCPrefix, kExprStructNew, subBox,
        kGCPrefix, kExprStructGet, superBox, 0,
        kExprI32Add, kExprLocalSet, 2,
        kExprLocalGet, 1, kExprLocalGet, 2,
        kGCPrefix, kExprStructSet, subBox, 2,
        kExprLocalGet, 0, kExprI32Const, 1, kExprI32Sub,
        kExprLocalTee, 0, kExprBrIf, 0,
      kExprEnd,
      kExprLocalGet, 2, kExprLocalGet, 1,
      kGCPrefix, kExprStructGet, subBox, 2, kExprI32Add,
    ]).exportFunc();

  let wasm = builder.instantiate({m: {escape: () => {}}}).exports;
  assertEquals(42, wasm.subtypeReadAcrossCall(42));
  assertEquals(-7, wasm.subtypeReadAcrossCall(-7));
  assertEquals([-128, 128], wasm.packedI8(0x1280));
  assertEquals([52, 52], wasm.packedI8(0x1234));
  assertEquals(2, wasm.loopRevisit(1));
  assertEquals(20, wasm.loopRevisit(4));
})();

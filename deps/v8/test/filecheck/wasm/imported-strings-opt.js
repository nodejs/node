// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --trace-turbo-graph --no-liftoff --wasm-opt
// Flags: --wasm-imported-strings-utf8 --wasm-shared

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const kRefSharedExtern = wasmRefType(kWasmExternRef).shared();
const kRefNullSharedExtern = wasmRefNullType(kWasmExternRef).shared();

// Verify that functions using imported strings (without other WasmGC features)
// trigger LoopPeelingPhase and WasmGCOptimizePhase, eliminating redundant
// string type checks.

// CHECK-LABEL: Begin compiling method jsStringLengthTwice using Turboshaft
// CHECK-LABEL: V8.TFTurboshaftLoopPeeling
// CHECK-LABEL: V8.TFTurboshaftWasmGCOptimize
// CHECK: WasmTypeCast(
// CHECK-NOT: WasmTypeCast(
// CHECK: Return(
{
  const builder = new WasmModuleBuilder();
  const kLength = builder.addImport('wasm:js-string', 'length', kSig_i_r);
  builder.addFunction('jsStringLengthTwice', kSig_i_r)
      .addBody([
        kExprLocalGet, 0,
        kExprCallFunction, kLength,
        kExprLocalGet, 0,
        kExprCallFunction, kLength,
        kExprI32Add,
      ])
      .exportFunc();
  const instance = builder.instantiate({}, {builtins: ['js-string']});
  instance.exports.jsStringLengthTwice('hello');
}

// CHECK-LABEL: Begin compiling method jsStringSharedConcat using Turboshaft
// CHECK-LABEL: V8.TFTurboshaftLoopPeeling
// CHECK-LABEL: V8.TFTurboshaftWasmGCOptimize
// CHECK: WasmTypeCast(
// CHECK-NOT: WasmTypeCast(
// CHECK: Return(
{
  const builder = new WasmModuleBuilder();
  const kSig_t_ss = makeSig(
      [kRefNullSharedExtern, kRefNullSharedExtern], [kRefSharedExtern]);
  const kConcat = builder.addImport('wasm:js-string', 'concat', kSig_t_ss);
  builder.addFunction('jsStringSharedConcat',
                      makeSig([kRefNullSharedExtern], [kRefSharedExtern]))
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 0,
        kExprCallFunction, kConcat,
      ])
      .exportFunc();
  const instance = builder.instantiate({}, {builtins: ['js-string']});
  instance.exports.jsStringSharedConcat('hello');
}

// Verify kStringEqualsShared preserves sharedness in StringEqImpl's IsNull
// check and skips the null check for non-nullable arguments.
// CHECK-LABEL: Begin compiling method jsStringSharedEquals using Turboshaft
// CHECK-LABEL: V8.TFTurboshaftLoopPeeling
// CHECK-LABEL: V8.TFTurboshaftWasmGCOptimize
// CHECK: IsNull({{.*}})[shared externref
// CHECK-NOT: IsNull(
// CHECK: Return(
{
  const builder = new WasmModuleBuilder();
  const kSig_i_ss = makeSig(
      [kRefNullSharedExtern, kRefNullSharedExtern], [kWasmI32]);
  const kEquals = builder.addImport('wasm:js-string', 'equals', kSig_i_ss);
  builder.addFunction(
      'jsStringSharedEquals',
      makeSig([kRefNullSharedExtern, kRefSharedExtern], [kWasmI32]))
      .addBody([
        kExprLocalGet, 0,
        kExprLocalGet, 1,
        kExprCallFunction, kEquals,
      ])
      .exportFunc();
  const instance = builder.instantiate({}, {builtins: ['js-string']});
  instance.exports.jsStringSharedEquals('hello', 'world');
}

// CHECK-LABEL: Begin compiling method utf8MeasureTwice using Turboshaft
// CHECK-LABEL: V8.TFTurboshaftLoopPeeling
// CHECK-LABEL: V8.TFTurboshaftWasmGCOptimize
// CHECK: WasmTypeCast(
// CHECK-NOT: WasmTypeCast(
// CHECK: Return(
{
  const builder = new WasmModuleBuilder();
  const kMeasure =
      builder.addImport('wasm:text-encoder', 'measureStringAsUTF8', kSig_i_r);
  builder.addFunction('utf8MeasureTwice', kSig_i_r)
      .addBody([
        kExprLocalGet, 0,
        kExprCallFunction, kMeasure,
        kExprLocalGet, 0,
        kExprCallFunction, kMeasure,
        kExprI32Add,
      ])
      .exportFunc();
  const instance = builder.instantiate({}, {builtins: ['text-encoder']});
  instance.exports.utf8MeasureTwice('hello');
}

// CHECK-LABEL: Begin compiling method utf8MeasureSharedTwice using Turboshaft
// CHECK-LABEL: V8.TFTurboshaftLoopPeeling
// CHECK-LABEL: V8.TFTurboshaftWasmGCOptimize
// CHECK: WasmTypeCast(
// CHECK-NOT: WasmTypeCast(
// CHECK: Return(
{
  const builder = new WasmModuleBuilder();
  const kSig_i_s = makeSig([kRefNullSharedExtern], [kWasmI32]);
  const kMeasureShared =
      builder.addImport('wasm:text-encoder', 'measureStringAsUTF8', kSig_i_s);
  builder.addFunction('utf8MeasureSharedTwice', kSig_i_s)
      .addBody([
        kExprLocalGet, 0,
        kExprCallFunction, kMeasureShared,
        kExprLocalGet, 0,
        kExprCallFunction, kMeasureShared,
        kExprI32Add,
      ])
      .exportFunc();
  const instance = builder.instantiate({}, {builtins: ['text-encoder']});
  instance.exports.utf8MeasureSharedTwice('hello');
}

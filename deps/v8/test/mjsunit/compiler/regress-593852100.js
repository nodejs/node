// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbo-instruction-scheduling
// Flags: --turbo-stress-instruction-scheduling --turbofan

function compute(x, y, results) {
  results[0] = Math.acos(x);
  results[1] = Math.acosh(y);
  results[2] = Math.asin(x);
  results[3] = Math.asinh(x);
  results[4] = Math.atan(x);
  results[5] = Math.atanh(x);
  results[6] = Math.atan2(x, y);
  results[7] = Math.cbrt(x);
  results[8] = Math.cos(x);
  results[9] = Math.cosh(x);
  results[10] = Math.exp(x);
  results[11] = Math.expm1(x);
  results[12] = Math.log(y);
  results[13] = Math.log1p(x);
  results[14] = Math.log10(y);
  results[15] = Math.log2(y);
  results[16] = Math.pow(y, x);
  results[17] = Math.sin(x);
  results[18] = Math.sinh(x);
  results[19] = Math.tan(x);
  results[20] = Math.tanh(x);
  results[21] = y % x;
}

const expected = new Float64Array(22);
const actual = new Float64Array(22);

%PrepareFunctionForOptimization(compute);
compute(0.25, 1.25, expected);
compute(0.25, 1.25, actual);
%OptimizeFunctionOnNextCall(compute);
compute(0.25, 1.25, actual);

assertOptimized(compute);
assertArrayEquals(expected, actual);

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
const sig_d_d = builder.addType(kSig_d_d);
const sig_d_id = builder.addType(makeSig([kWasmI32, kWasmF64], [kWasmF64]));
const sin_import = builder.addImport('Math', 'sin', sig_d_d);

// callee: too large to be inlined into caller, and it contains a call so it
// builds a real frame (prologue pushes lr/fp/marker/instance at sp).
const nops = new Array(520).fill(kExprNop);
const callee = builder.addFunction('callee', sig_d_id)
  .addBody([
    ...nops,
    kExprLocalGet, 0,
    kExprI32Const, 99,
    kExprI32Eq,
    kExprIf, kWasmVoid,
      kExprLocalGet, 1,
      kExprCallFunction, sin_import,
      kExprDrop,
    kExprEnd,
    kExprLocalGet, 1,
  ]).exportFunc();

// caller(mode, x): final block is
// f64.add -> call Math.sin -> return_call callee.
const caller = builder.addFunction('caller', sig_d_id)
  .addLocals(kWasmI32, 1)
  .addBody([
    kExprLocalGet, 0,
    kExprI32Eqz,
    kExprIf, kWasmVoid,
      kExprI32Const, ...wasmSignedLeb(50000),
      kExprLocalSet, 2,
      kExprLoop, kWasmVoid,
        kExprLocalGet, 2,
        kExprI32Const, 1,
        kExprI32Sub,
        kExprLocalTee, 2,
        kExprBrIf, 0,
      kExprEnd,
      kExprLocalGet, 1,
      kExprReturn,
    kExprEnd,
    kExprI32Const, 0,
    kExprLocalGet, 1,
    ...wasmF64Const(1.0),
    kExprF64Add,
    kExprCallFunction, sin_import,
    kExprReturnCall, callee.index,
  ]).exportFunc();

const instance = builder.instantiate({ Math: Math });
%WasmTierUpFunction(instance.exports.caller);
%WasmTierUpFunction(instance.exports.callee);
const r = instance.exports.caller(1, 0.5);
assertEquals(Math.sin(1.5), r);

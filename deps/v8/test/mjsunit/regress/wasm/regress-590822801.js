// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
const sig_i_iii = makeSig([kWasmI32, kWasmI32, kWasmI32], [kWasmI32]);
const sig_l_lll = makeSig([kWasmI64, kWasmI64, kWasmI64], [kWasmI64]);

// Pass raw bit patterns as i32/i64 and reinterpret inside Wasm so JS/host float
// conversions do not silence signalling NaNs before the Wasm operations run.
function addF32Op(name, mul_on_lhs, add_or_sub) {
  const body = mul_on_lhs
      ? [
          kExprLocalGet, 1, kExprF32ReinterpretI32,
          kExprLocalGet, 2, kExprF32ReinterpretI32,
          kExprF32Mul,
          kExprLocalGet, 0, kExprF32ReinterpretI32,
          add_or_sub,
          kExprI32ReinterpretF32,
        ]
      : [
          kExprLocalGet, 0, kExprF32ReinterpretI32,
          kExprLocalGet, 1, kExprF32ReinterpretI32,
          kExprLocalGet, 2, kExprF32ReinterpretI32,
          kExprF32Mul,
          add_or_sub,
          kExprI32ReinterpretF32,
        ];
  builder.addFunction(name, sig_i_iii).addBody(body).exportFunc();
}

function addF64Op(name, mul_on_lhs, add_or_sub) {
  const body = mul_on_lhs
      ? [
          kExprLocalGet, 1, kExprF64ReinterpretI64,
          kExprLocalGet, 2, kExprF64ReinterpretI64,
          kExprF64Mul,
          kExprLocalGet, 0, kExprF64ReinterpretI64,
          add_or_sub,
          kExprI64ReinterpretF64,
        ]
      : [
          kExprLocalGet, 0, kExprF64ReinterpretI64,
          kExprLocalGet, 1, kExprF64ReinterpretI64,
          kExprLocalGet, 2, kExprF64ReinterpretI64,
          kExprF64Mul,
          add_or_sub,
          kExprI64ReinterpretF64,
        ];
  builder.addFunction(name, sig_l_lll).addBody(body).exportFunc();
}

addF32Op('f32_mla_rhs', false, kExprF32Add);
addF32Op('f32_mla_lhs', true, kExprF32Add);
addF32Op('f32_mls_rhs', false, kExprF32Sub);
addF64Op('f64_mla_rhs', false, kExprF64Add);
addF64Op('f64_mla_lhs', true, kExprF64Add);
addF64Op('f64_mls_rhs', false, kExprF64Sub);

const instance = builder.instantiate();
const {
  f32_mla_rhs,
  f32_mla_lhs,
  f32_mls_rhs,
  f64_mla_rhs,
  f64_mla_lhs,
  f64_mls_rhs,
} = instance.exports;

const kF32Zero = 0x00000000;
const kF32One = 0x3f800000;
const kF32Inf = 0x7f800000;
const kF32NegInf = 0xff800000 | 0;
const kF32QNaN1 = 0x7fc00001;
const kF32QNaN2 = 0x7fc00002;
const kF32SNaN1 = 0x7f800001;
const kF32SNaN2 = 0x7f800002;

const f32_cases = [
  [kF32One, kF32Zero, kF32Inf],
  [kF32Inf, kF32NegInf, kF32One],
  [kF32Inf, kF32Inf, kF32One],
  [kF32One, kF32QNaN1, kF32SNaN2],
  [kF32One, kF32QNaN1, kF32One],
  [kF32QNaN1, kF32QNaN2, kF32One],
  [kF32QNaN1, kF32SNaN2, kF32One],
  [kF32SNaN1, kF32SNaN2, kF32One],
];

const kF64Zero = 0x0000000000000000n;
const kF64One = 0x3ff0000000000000n;
const kF64Inf = 0x7ff0000000000000n;
const kF64NegInf = BigInt.asIntN(64, 0xfff0000000000000n);
const kF64QNaN1 = 0x7ff8000000000001n;
const kF64QNaN2 = 0x7ff8000000000002n;
const kF64SNaN1 = 0x7ff0000000000001n;
const kF64SNaN2 = 0x7ff0000000000002n;

const f64_cases = [
  [kF64One, kF64Zero, kF64Inf],
  [kF64Inf, kF64NegInf, kF64One],
  [kF64Inf, kF64Inf, kF64One],
  [kF64One, kF64QNaN1, kF64SNaN2],
  [kF64One, kF64QNaN1, kF64One],
  [kF64QNaN1, kF64QNaN2, kF64One],
  [kF64QNaN1, kF64SNaN2, kF64One],
  [kF64SNaN1, kF64SNaN2, kF64One],
];

const f32_fns = [
  ['f32_mla_rhs', f32_mla_rhs],
  ['f32_mla_lhs', f32_mla_lhs],
  ['f32_mls_rhs', f32_mls_rhs],
];
const f64_fns = [
  ['f64_mla_rhs', f64_mla_rhs],
  ['f64_mla_lhs', f64_mla_lhs],
  ['f64_mls_rhs', f64_mls_rhs],
];

for (const [name, fn] of f32_fns) {
  const liftoff = f32_cases.map(([a, b, c]) => fn(a, b, c));
  %WasmTierUpFunction(fn);
  const turbofan = f32_cases.map(([a, b, c]) => fn(a, b, c));
  assertEquals(liftoff, turbofan, name);
}

for (const [name, fn] of f64_fns) {
  const liftoff = f64_cases.map(([a, b, c]) => fn(a, b, c));
  %WasmTierUpFunction(fn);
  const turbofan = f64_cases.map(([a, b, c]) => fn(a, b, c));
  assertEquals(liftoff, turbofan, name);
}

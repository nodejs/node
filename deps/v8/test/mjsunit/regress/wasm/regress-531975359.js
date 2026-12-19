// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// ref.eq in unreachable code must still reject an explicit i32 operand.
const builder = new WasmModuleBuilder();
builder.addFunction('f', kSig_i_v).addBody([
  kExprBlock, kWasmI32,
    kExprI32Const, 0, kExprI32Const, 1, kExprI32Const, 22,
    kExprBr, 0,
    kExprI32Const, 3,
    kExprRefEq,
  kExprEnd,
]);
assertFalse(WebAssembly.validate(builder.toBuffer()));
assertThrows(
    () => builder.toModule(), WebAssembly.CompileError,
    /ref.eq\[1\] expected either eqref or \(ref null shared eq\), found i32.const of type i32/);

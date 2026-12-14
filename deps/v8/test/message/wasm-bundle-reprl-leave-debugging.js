// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --bundle-reprl --allow-natives-syntax

// JS_BUNDLE_SCRIPT
d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");
%WasmEnterDebugging();
const builder = new WasmModuleBuilder();
builder.addFunction("f", kSig_i_v).exportFunc().addBody(wasmI32Const(42));
const f = builder.instantiate().exports.f;
f();
print("part 1:", %IsWasmDebugFunction(f));
throw new Error("part 1 throws");

// JS_BUNDLE_SCRIPT
d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");
// Same module wire bytes (may hit NativeModuleCache):
const b1 = new WasmModuleBuilder();
b1.addFunction("f", kSig_i_v).exportFunc().addBody(wasmI32Const(42));
const f1 = b1.instantiate().exports.f;
f1();
print("part 2 same module:", %IsWasmDebugFunction(f1));

// New module wire bytes (verifies keep_in_debug_state was reset):
const b2 = new WasmModuleBuilder();
b2.addFunction("g", kSig_i_v).exportFunc().addBody(wasmI32Const(43));
const g = b2.instantiate().exports.g;
g();
print("part 2 new module:", %IsWasmDebugFunction(g));

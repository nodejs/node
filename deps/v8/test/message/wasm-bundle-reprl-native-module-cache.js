// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --bundle-reprl --allow-natives-syntax --expose-gc
// Keep Wasm functions uncompiled until first call so we can distinguish a
// fresh NativeModule (uncompiled) from a cached one (already compiled) without
// depending on specific Wasm compiler tiers.
// Flags: --wasm-lazy-compilation

// JS_BUNDLE_SCRIPT
d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");
const builder = new WasmModuleBuilder();
builder.addFunction("f", kSig_i_v).exportFunc().addBody(wasmI32Const(42));
const wire_bytes = builder.toBuffer();

const f1 =
    new WebAssembly.Instance(new WebAssembly.Module(wire_bytes)).exports.f;
print("part 1 before call, uncompiled:", %IsUncompiledWasmFunction(f1));
f1();
print("part 1 after call, uncompiled:", %IsUncompiledWasmFunction(f1));

// Within the same REPRL run, NativeModuleCache still shares the compiled code.
const f1_cached =
    new WebAssembly.Instance(new WebAssembly.Module(wire_bytes)).exports.f;
print("part 1 cache hit, uncompiled:", %IsUncompiledWasmFunction(f1_cached));

// JS_BUNDLE_SCRIPT
d8.file.execute("test/mjsunit/wasm/wasm-module-builder.js");
const builder = new WasmModuleBuilder();
builder.addFunction("f", kSig_i_v).exportFunc().addBody(wasmI32Const(42));
const wire_bytes = builder.toBuffer();

// Across REPRL runs, NativeModuleCache is cleared so part 2 creates a fresh
// NativeModule instead of reusing part 1's compiled one.
const m2 = new WebAssembly.Module(wire_bytes);
const f2 = new WebAssembly.Instance(m2).exports.f;
print("part 2 fresh, uncompiled:", %IsUncompiledWasmFunction(f2));

// Compile part 2's function, collect part 1's evicted NativeModule, and verify
// its teardown does not evict part 2's cached NativeModule.
f2();
gc();
const f2_cached =
    new WebAssembly.Instance(new WebAssembly.Module(wire_bytes)).exports.f;
print("part 2 cache hit after gc, uncompiled:",
      %IsUncompiledWasmFunction(f2_cached));

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Regression test for crbug.com/591157031:
// When a suspended JSPI stack is resumed with a rejection via
// Builtin::kWasmReject, Generate_WasmResumeHelper must enter an INTERNAL frame
// after leaving the WASM_JSPI suspend frame so that WasmToJsWrapper's return PC
// stays paired with its frame if GC or stack walking runs inside
// Runtime::kThrow.

function testRejectWithGC(catchInWasm) {
  let rejectPromise;
  const promise = new Promise((_, r) => { rejectPromise = r; });
  const suspending = new WebAssembly.Suspending(() => promise);

  const builder = new WasmModuleBuilder();
  const imp = builder.addImport('env', 's', kSig_i_v);
  if (catchInWasm) {
    const tag = builder.addImportedTag('env', 'js_tag', kSig_v_r);
    builder.addFunction('inner', kSig_r_v)
        .addBody([
          kExprBlock, kExternRefCode,
            kExprTryTable, kWasmVoid, 1,
            kCatchNoRef, tag, 0,
              kExprCallFunction, imp,
              kExprDrop,
            kExprEnd,
            kExprRefNull, kExternRefCode,
          kExprEnd,
        ])
        .exportFunc();
  } else {
    builder.addFunction('inner', kSig_i_v)
        .addBody([kExprCallFunction, imp])
        .exportFunc();
  }

  const inst = builder.instantiate({
    env: { s: suspending, js_tag: WebAssembly.JSTag },
  });
  const promising = WebAssembly.promising(inst.exports.inner);
  const res = promising();
  let observed;
  if (catchInWasm) {
    assertPromiseResult(res, value => { observed = value; });
  } else {
    assertPromiseResult(
        res,
        () => assertUnreachable('expected rejection'),
        err => { observed = err; });
  }

  // Microtasks run under a non-verbose, non-capturing TryCatch, so
  // Isolate::Throw does not allocate a message object. To trigger a Scavenge
  // inside Runtime::kThrow, we run the microtask checkpoint under an optimized
  // Maglev frame (`caller`) with an inlined strict method (`invoke`) whose
  // receiver is an unboxed Float64: Debug::OnThrow -> PredictExceptionCatcher
  // -> OptimizedJSFrame::Summarize allocates a HeapNumber for that receiver
  // after %SimulateNewspaceFull(). (Passes vacuously if Maglev is disabled.)
  let trigger = false;
  function callback() {
    if (trigger) {
      d8.debugger.enable();
      rejectPromise({ marker: 42 });
      %SimulateNewspaceFull();
      %PerformMicrotaskCheckpoint();
      d8.debugger.disable();
    }
  }
  %NeverOptimizeFunction(callback);

  Number.prototype.invoke = function(fn) {
    'use strict';
    fn();
    return this;
  };
  function caller(fn, x) {
    return Math.sin(x).invoke(fn);
  }
  %PrepareFunctionForOptimization(Number.prototype.invoke);
  %PrepareFunctionForOptimization(caller);
  for (let i = 0; i < 5; i++) caller(callback, i + 0.5);
  %OptimizeMaglevOnNextCall(caller);
  caller(callback, 1.5);

  trigger = true;
  caller(callback, 1.5);
  assertEquals(42, observed.marker);
}

testRejectWithGC(false);
testRejectWithGC(true);

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbo-optimize-inlined-js-wasm-wrappers

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

// Minimal Wasm function to trigger JSWasmInliningPhase and WasmOptimizationPhase
// (the only phase running BranchElimination::kLATE).
const builder = new WasmModuleBuilder();
builder.addFunction('w', kSig_v_v).addBody([]).exportFunc();
const w = builder.instantiate().exports.w;

let g = 0;

function bar(a, b, f1, f2) {
  a |= 0;
  b |= 0;
  if (a) {
    // Folded to `a` by MachineOperatorReducer in WasmOptimizationPhase, so
    // `if (!a2)` survives until WasmOptimizationPhase before folding `z` to 0.
    let a2 = a & -1;
    let z = 0;
    if (f1) z = b;
    while (true) {
      // Alternating + and ^ delays constant folding across GraphReducer revisit
      // waves once `z` folds to 0.
      let c_entry = (((z + 7) ^ 9) + 11 | 0) > 25;
      let c_eff = (((z + 5) ^ 7) + 9 | 0) > 11;
      let c0 = ((((z + 3) ^ 5) + 7) ^ 9) > 4;
      let d1 = (((((z + 15) ^ 17) + 19) ^ 21) + 23) | 0;
      let c2 = ((((z + 11) ^ 13) + 15) ^ 17) > 3;
      let c_k1 = ((z + 1) ^ 3) > 2;
      let v1 = (((((z + 13) ^ 15) + 17) ^ 19) + 21 | 0) > 20;
      if (c_entry) g = 1;
      while (true) {
        if (z) {
          // Prevents LoopPeelingPhase from peeling this loop.
          while (b === 1) {
            if (f1) break;
          }
        }
        if (c_eff) g = 2;
        let x = c0 ? v1 : false;
        let y = false;
        let d = 0;
        if (c2) {
          y = x;
          d = d1;
        }
        let y2 = y;
        if (c_k1) y2 = false;
        if (f2) y2 = true;
        if (y2) {
          if (b === 2) break;
          return (b + d) | 0;
        }
        if (f1) break;
      }
      if (!a2) z = b;
      if (f1) return 0;
    }
  }
  return 0;
}

function foo(a, b) {
  w();
  return bar(a, b, false, false);
}

%PrepareFunctionForOptimization(bar);
%PrepareFunctionForOptimization(foo);
bar(1, 100, true, false);
bar(1, 0, true, false);
bar(1, 1, true, false);
bar(1, 0, true, true);
bar(1, 2, true, true);
foo(0, 0);
%OptimizeFunctionOnNextCall(foo);
assertEquals(0, foo(0, 0));

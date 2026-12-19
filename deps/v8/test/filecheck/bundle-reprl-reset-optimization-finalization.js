// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --bundle-reprl --allow-natives-syntax --turbofan
// Flags: --no-optimize-on-next-call-optimizes-to-maglev
// Flags: --concurrent-recompilation

// JS_BUNDLE_SCRIPT
// Part 1: Leave optimization finalization disabled at the end of Part 1
// without calling %FinalizeOptimization().
%DisableOptimizationFinalization();

// JS_BUNDLE_SCRIPT
// Part 2: Verify ResetIsolateStateForReprl() re-enabled optimization
// finalization so concurrent TurboFan compilation jobs in Part 2 get
// installed automatically.
// CHECK: true
const kTurboFanned = 1 << 5;
function f(x) {
  return x + 1;
}
%PrepareFunctionForOptimization(f);
f(1);
f(2);
%OptimizeFunctionOnNextCall(f, "concurrent");
f(3);
%WaitForBackgroundOptimization();
// Execute f() to hit a stack check and handle the INSTALL_CODE interrupt.
f(4);
print((%GetOptimizationStatus(f) & kTurboFanned) !== 0);

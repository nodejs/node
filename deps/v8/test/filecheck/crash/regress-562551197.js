// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --hole-fuzzing --turbofan --turbolev
// Flags: --no-optimize-on-next-call-optimizes-to-maglev

// CHECK: Caught harmless signal (SIG{{(TRAP|ILL)}})

const { getExtrasBindingObject } = d8;
const { getContinuationPreservedEmbedderData, setContinuationPreservedEmbedderData } = getExtrasBindingObject();
function getHole() {
  return getContinuationPreservedEmbedderData();
}
function trigger(hole) {
  let arr = [];
  arr[0] = hole;
}
%PrepareFunctionForOptimization(getHole);
%PrepareFunctionForOptimization(trigger);
getHole();
trigger();
%OptimizeFunctionOnNextCall(getHole);
%OptimizeFunctionOnNextCall(trigger);
setContinuationPreservedEmbedderData(%LeakHole());
let hole = getHole();
trigger(hole);

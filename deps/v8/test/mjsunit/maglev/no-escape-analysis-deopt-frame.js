// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --no-maglev-escape-analysis

// With --no-maglev-escape-analysis, an InlinedAllocation referenced only by a
// deopt frame (the cold `if (doDeopt)` branch has no feedback for `o.x`) must
// still be forced to escape and marked analysed rather than elided.
function testNoEscapeAnalysisDeoptFrame(doDeopt) {
  const o = {x: 7};
  if (doDeopt) {
    %DeoptimizeNow();
    return o.x + doDeopt;
  }
  return 7;
}

%PrepareFunctionForOptimization(testNoEscapeAnalysisDeoptFrame);
assertEquals(7, testNoEscapeAnalysisDeoptFrame(0));
assertEquals(7, testNoEscapeAnalysisDeoptFrame(0));
%OptimizeFunctionOnNextCall(testNoEscapeAnalysisDeoptFrame);
assertEquals(7, testNoEscapeAnalysisDeoptFrame(0));
assertEquals(8, testNoEscapeAnalysisDeoptFrame(1));

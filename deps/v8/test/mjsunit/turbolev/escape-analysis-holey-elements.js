// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan
// Flags: --turbolev-escape-analysis

// Loads from an elided holey array, where escape analysis leaves a hole check
// on a value that is known to be the hole or known not to be.

function load(s, i) {
  const o = {elements: [s, , s + '!']};
  %AssertEscapeAnalysisElided(o);
  switch (i) {
    case 0:
      return o.elements[0];
    case 1:
      return o.elements[1];
    default:
      return o.elements[2];
  }
}

%PrepareFunctionForOptimization(load);
for (let i = 0; i < 3; i++) load('x', i);
%OptimizeFunctionOnNextCall(load);
assertEquals('x', load('x', 0));
assertEquals(undefined, load('x', 1));
assertEquals('x!', load('x', 2));
assertOptimized(load);

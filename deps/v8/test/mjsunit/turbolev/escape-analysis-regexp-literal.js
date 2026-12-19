// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc --verify-heap
// Flags: --turbolev --turbolev-escape-analysis --turbofan

// With the sandbox, the data field of a regexp literal is a trusted pointer.
function unusedLiteral(s, deopt) {
  const re = /a+/g;
  %AssertEscapeAnalysisElided(re);
  if (deopt) {
    // Unreached during warmup, so this is an eager deopt that materializes
    // the literal.
    return [re];
  }
  return s.length;
}

%PrepareFunctionForOptimization(unusedLiteral);
assertEquals(3, unusedLiteral('aab', false));
assertEquals(3, unusedLiteral('aab', false));

%OptimizeFunctionOnNextCall(unusedLiteral);
assertEquals(3, unusedLiteral('aab', false));
assertOptimized(unusedLiteral);

const [re] = unusedLiteral('aab', true);
assertUnoptimized(unusedLiteral);
gc();
assertTrue(re instanceof RegExp);
assertEquals('a+', re.source);
assertEquals('g', re.flags);
assertEquals(0, re.lastIndex);
assertEquals(['aa'], re.exec('baab'));
assertEquals(3, re.lastIndex);

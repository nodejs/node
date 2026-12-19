// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// Ensure pure-Int32 phis are not widened to Float64 when deopt frames add a
// kNonTruncated use hint.

// {Tagged, NonTruncated} with an Int32 phi -> stays tagged.
function testTaggedAndNonTruncated(cond, a, b, o) {
  let x;
  if (cond) {
    x = (a + 1) | 0;
  } else {
    x = (b + 2) | 0;
  }
  o.p = x;
  return x;
}

// Return (records kTagged) + deopt-frame kNonTruncated with an Int32 phi ->
// stays tagged.
function testReturnAndNonTruncated(cond, a, b, o) {
  let x;
  if (cond) {
    x = (a + 1) | 0;
  } else {
    x = (b + 2) | 0;
  }
  o.q;
  return x;
}

// {NonTruncated} only (no kTagged use, since `x === null` folds away before
// phi untagging) with an Int32 phi -> untags to Int32 instead of Float64.
function testOnlyNonTruncated(cond, a, b, o) {
  let x;
  if (cond) {
    x = (a + 1) | 0;
  } else {
    x = (b + 2) | 0;
  }
  o.q;
  return x === null;
}

const o = {p: 0, q: 1};

%PrepareFunctionForOptimization(testTaggedAndNonTruncated);
assertEquals(2, testTaggedAndNonTruncated(true, 1, 2, o));
assertEquals(4, testTaggedAndNonTruncated(false, 1, 2, o));
%OptimizeFunctionOnNextCall(testTaggedAndNonTruncated);
assertEquals(2, testTaggedAndNonTruncated(true, 1, 2, o));
assertEquals(4, testTaggedAndNonTruncated(false, 1, 2, o));
assertEquals(4, o.p);
assertOptimized(testTaggedAndNonTruncated);

%PrepareFunctionForOptimization(testReturnAndNonTruncated);
assertEquals(2, testReturnAndNonTruncated(true, 1, 2, o));
assertEquals(4, testReturnAndNonTruncated(false, 1, 2, o));
%OptimizeFunctionOnNextCall(testReturnAndNonTruncated);
assertEquals(2, testReturnAndNonTruncated(true, 1, 2, o));
assertEquals(4, testReturnAndNonTruncated(false, 1, 2, o));
assertOptimized(testReturnAndNonTruncated);

%PrepareFunctionForOptimization(testOnlyNonTruncated);
assertFalse(testOnlyNonTruncated(true, 1, 2, o));
assertFalse(testOnlyNonTruncated(false, 1, 2, o));
%OptimizeFunctionOnNextCall(testOnlyNonTruncated);
assertFalse(testOnlyNonTruncated(true, 1, 2, o));
assertFalse(testOnlyNonTruncated(false, 1, 2, o));
assertOptimized(testOnlyNonTruncated);

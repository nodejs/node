// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --turbolev --turbolev-regexp-quick-check

function optimize(f, ...warmup) {
  %PrepareFunctionForOptimization(f);
  for (const args of warmup) f(...args);
  %OptimizeFunctionOnNextCall(f);
}

// KNA caching of lastIndex must be invalidated by RegExpExecQuickCheckRejects
// when a global/sticky quick-check reject resets lastIndex to 0, and also works
// properly with String.prototype.match and repeated loads.
(function testLastIndexResetNotMaskedByKNA() {
  function f(re, s) {
    re.lastIndex = 5;
    const m = re.exec(s);
    return [m, re.lastIndex];
  }
  const reGlobal = /^a/g;
  const reSticky = /a/y;
  const rePlain = /^a/;
  optimize(f, [reGlobal, "zzzzzz"], [reSticky, "zzzzzz"], [rePlain, "zzzzzz"]);
  assertEquals([null, 0], f(reGlobal, "zzzzzz"));
  assertEquals([null, 0], f(reSticky, "zzzzzz"));
  assertEquals([null, 5], f(rePlain, "zzzzzz"));
  assertEquals([null, 0], f(reGlobal, "ab"));
  assertEquals([null, 0], f(reSticky, "ab"));
  assertOptimized(f);

  function matchWithLastIndex(re, s) {
    re.lastIndex = 5;
    const m = s.match(re);
    return [m ? m[0] : null, re.lastIndex];
  }
  optimize(matchWithLastIndex, [reGlobal, "zzzzzz"], [reSticky, "zzzzzz"],
           [reGlobal, "azzzzz"]);
  assertEquals([null, 0], matchWithLastIndex(reGlobal, "zzzzzz"));
  assertEquals(["a", 0], matchWithLastIndex(reGlobal, "azzzzz"));
  assertEquals([null, 0], matchWithLastIndex(reSticky, "zzzzzz"));
  assertOptimized(matchWithLastIndex);

  function repeatedExec(re, s1, s2) {
    const a = re.exec(s1);
    const li1 = re.lastIndex;
    const b = re.exec(s2);
    return [a ? a[0] : null, li1, b ? b[0] : null, re.lastIndex];
  }
  const reG = /ab/g;
  optimize(repeatedExec, [reG, "abxx", "zzzz"], [reG, "zzzz", "abxx"]);
  reG.lastIndex = 0;
  assertEquals(["ab", 2, null, 0], repeatedExec(reG, "abxx", "zzzz"));
  reG.lastIndex = 2;
  assertEquals([null, 0, "ab", 2], repeatedExec(reG, "zzzz", "abxx"));
  assertOptimized(repeatedExec);
})();

// Setting lastIndex to negative or non-Smi values inside the function (both
// constants and untagged Int32/Float64 values) must deopt/handle cleanly when
// BuildCheckRegExpLastIndex reuses the KNA-cached store.
(function testInvalidLastIndexFromKNA() {
  const re = /a/g;

  function negConst(r, s) {
    r.lastIndex = -1;
    return r.exec(s).index;
  }
  optimize(negConst, [re, "a"]);
  assertEquals(0, negConst(re, "a"));

  function floatConst(r, s) {
    r.lastIndex = 1.5;
    return r.exec(s).index;
  }
  optimize(floatConst, [re, "ba"]);
  assertEquals(1, floatConst(re, "ba"));

  function untaggedInt32(r, s, x) {
    r.lastIndex = (x | 0) - 1;
    return r.exec(s).index;
  }
  optimize(untaggedInt32, [re, "aaa", 2], [re, "aaa", 1]);
  assertEquals(1, untaggedInt32(re, "aaa", 2));
  assertEquals(0, untaggedInt32(re, "aaa", 1));
  assertOptimized(untaggedInt32);
  // Negative Int32 triggers deopt from BuildCheckRegExpLastIndex.
  assertEquals(0, untaggedInt32(re, "aaa", 0));

  function untaggedFloat64(r, s, x) {
    r.lastIndex = x + 0.5;
    return r.exec(s).index;
  }
  optimize(untaggedFloat64, [re, "aaa", 0.5], [re, "aaa", 1.5]);
  assertEquals(1, untaggedFloat64(re, "aaa", 0.5));
  assertEquals(2, untaggedFloat64(re, "aaa", 1.5));
  assertOptimized(untaggedFloat64);
  assertEquals(1, untaggedFloat64(re, "aaa", 1.0));
  assertEquals(0, untaggedFloat64(re, "aaa", -1.0));
})();

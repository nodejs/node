// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc --verify-heap
// Flags: --turbolev --turbolev-escape-analysis --turbofan

// A polymorphic load with a dead arm that reads at the offset of the trusted
// data pointer of a regexp literal. The TrustedConstant must not propagate into
// other objects' fields or FrameStates (ResolveLoadBase), and when the regexp
// stays elided the dead load must become DeadValue (Elider::ProcessLoad).

// Make the initial JSRegExp map unstable.
const unstable = /z/;
unstable.extra = 1;

let steps = 0;
function keepGoing() {
  return (++steps % 3) !== 0;
}
%NeverOptimizeFunction(keepGoing);

function fn(x) {
  return x;
}

// C has lastIndex at the offset of the data field of a JSRegExp.
class C {
  constructor(v) {
    this.lastIndex = v;
  }
}
const c = new C(1);
c.lastIndex = 'b';
c.lastIndex = fn;

// F has the instance size of a JSRegExp and lastIndex at the same offset, so
// both maps share one arm of the polymorphic access. Adding lastIndex
// transitions the map, making the receiver's map a loop Phi.
function F(full) {
  this.p0 = 1;
  this.p1 = 2;
  if (full) this.lastIndex = 1;
}
for (let i = 0; i < 20; i++) new F(true);
const f = new F(true);
f.lastIndex = 'y';
f.lastIndex = fn;

const warmupRe = /a/g;
warmupRe.lastIndex = fn;

// Case 1: The regexp literal stays elided; Elider::ProcessLoad replaces the
// dead tagged load of JSRegExp::data_ with DeadValue.
(function testElidedRegExp() {
  function loadAndStore(o, dummy, n) {
    let r = 0;
    while (keepGoing()) {
      r = o.lastIndex((dummy.d = o.lastIndex, n + 1, dummy.d = 1));
    }
    return r;
  }

  function trigger(n, deopt) {
    const dummy = { d: 1 };
    const re = /a+/g;
    %AssertEscapeAnalysisElided(dummy);
    %AssertEscapeAnalysisElided(re);
    re.lastIndex = fn;
    const r = loadAndStore(re, dummy, n);
    if (deopt) {
      return [re, dummy, r];
    }
    return dummy.d + r;
  }

  %PrepareFunctionForOptimization(fn);
  %PrepareFunctionForOptimization(loadAndStore);
  %PrepareFunctionForOptimization(trigger);
  const d = { d: 1 };
  for (const o of [c, f, warmupRe]) {
    steps = 0;
    loadAndStore(o, d, 1);
  }
  steps = 0;
  trigger(1, false);
  steps = 0;
  trigger(1, false);

  %OptimizeFunctionOnNextCall(trigger);
  steps = 0;
  assertEquals(2, trigger(1, false));
  assertOptimized(trigger);

  steps = 0;
  const [re, dummy, r] = trigger(1, true);
  assertUnoptimized(trigger);
  gc();
  assertTrue(re instanceof RegExp);
  assertEquals('a+', re.source);
  assertEquals('g', re.flags);
  assertEquals(fn, re.lastIndex);
  assertEquals(1, dummy.d);
  assertEquals(1, r);
})();

// Case 2: The regexp literal escapes later, while an unrelated elided object
// stores the dead tagged load into a tagged field. ResolveLoadBase must not
// propagate the TrustedConstant into loaded_values, dummy's field, or
// FrameStates.
(function testEscapedRegExp() {
  function loadAndStore(o, doLoad, dummy, n) {
    let r = 0;
    while (keepGoing()) {
      if (doLoad) r = o.lastIndex((dummy.d = o.lastIndex, n + 1, dummy.d = 1));
      o.lastIndex = fn;
    }
    return r;
  }

  let sink;

  function trigger(n, deopt) {
    const dummy = { d: 1 };
    %AssertEscapeAnalysisElided(dummy);
    const re = /a+/g;
    re.lastIndex = fn;
    const r = loadAndStore(re, true, dummy, n);
    if (deopt) {
      sink = re;
      return [dummy, r];
    }
    return dummy.d + r;
  }

  %PrepareFunctionForOptimization(fn);
  %PrepareFunctionForOptimization(loadAndStore);
  %PrepareFunctionForOptimization(trigger);
  const d = { d: 1 };
  for (const o of [c, f, warmupRe]) {
    steps = 0;
    loadAndStore(o, true, d, 1);
  }
  steps = 0;
  loadAndStore(new F(false), false, d, 1);
  steps = 0;
  trigger(1, false);
  steps = 0;
  trigger(1, false);

  %OptimizeFunctionOnNextCall(trigger);
  steps = 0;
  assertEquals(2, trigger(1, false));
  assertOptimized(trigger);

  steps = 0;
  const [dummy, r] = trigger(1, true);
  assertUnoptimized(trigger);
  gc();
  assertTrue(sink instanceof RegExp);
  assertEquals('a+', sink.source);
  assertEquals('g', sink.flags);
  assertEquals(fn, sink.lastIndex);
  assertEquals(1, dummy.d);
  assertEquals(1, r);
})();

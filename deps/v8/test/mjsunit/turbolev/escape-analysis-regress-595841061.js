// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis

// Verify that unreachable polymorphic map-dispatch arms cannot fold
// wrong-typed elided fields into LoadContextSlot.

function makeClosure(init) {
  let v = init;
  if (init === -1) v = 0;
  return function f() {
    return v;
  };
}

const f1 = makeClosure(1);
const f2 = makeClosure(2);
%PrepareFunctionForOptimization(f1);

function C2(fn) {
  this.m = fn;
}
Object.defineProperty(C2.prototype, 'g', {
  get() {
    const fn = this.m;
    return fn();
  },
});
const c2Getter = Object.getOwnPropertyDescriptor(C2.prototype, 'g').get;
%PrepareFunctionForOptimization(c2Getter);

(function testConstantMapAndNonContextString() {
  // Keep C1 above the eager-inlining threshold (by passing `p`) so C1 is
  // inlined by InlinerPhase rather than folded in MaglevGraphBuilderPhase.
  function C1(p) {
    this.x = {a: p, b: p, c: 'not_a_context', d: p};
  }
  C1.prototype.g = 42;

  function makeC1(p) {
    return new C1(p);
  }
  function read(o) {
    return o.g;
  }
  function test(p) {
    const o = makeC1(p);
    return read(o);
  }

  %PrepareFunctionForOptimization(C1);
  %PrepareFunctionForOptimization(makeC1);
  %PrepareFunctionForOptimization(read);
  %PrepareFunctionForOptimization(test);

  assertEquals(1, read(new C2(f1)));
  assertEquals(2, read(new C2(f2)));
  assertEquals(42, read(new C1()));
  assertEquals(42, test());
  assertEquals(42, test());

  %OptimizeFunctionOnNextCall(test);
  assertEquals(42, test());
  assertOptimized(test);
})();

(function testPhiMapAndNonConstantContext() {
  const box = {prop: 'not_a_context'};
  function getBox() {
    return box;
  }
  %NeverOptimizeFunction(getBox);

  function C1(cond, p, c) {
    this.x = {a: p, b: p, c: c, d: p};
    if (cond) this.extra = 1;
  }
  C1.prototype.g = 42;

  function makeC1(cond, p, c) {
    return new C1(cond, p, c);
  }
  function read(o) {
    return o.g;
  }
  function test(cond, p) {
    const c = getBox().prop;
    const o = makeC1(cond, p, c);
    return read(o);
  }

  %PrepareFunctionForOptimization(C1);
  %PrepareFunctionForOptimization(makeC1);
  %PrepareFunctionForOptimization(read);
  %PrepareFunctionForOptimization(test);

  assertEquals(1, read(new C2(f1)));
  assertEquals(2, read(new C2(f2)));
  assertEquals(42, read(new C1(false)));
  assertEquals(42, read(new C1(true)));
  assertEquals(42, test(false));
  assertEquals(42, test(true));

  %OptimizeFunctionOnNextCall(test);
  assertEquals(42, test(false));
  assertOptimized(test);
})();

(function testUnstablePhiMapAfterSideEffect() {
  function noop() {}
  %NeverOptimizeFunction(noop);

  const box = {prop: 'not_a_context'};
  function getBox() {
    return box;
  }
  %NeverOptimizeFunction(getBox);

  function C1(cond, p, c) {
    this.x = {a: p, b: p, c: c, d: p};
    if (cond) this.extra = 1;
  }
  C1.prototype.g = 42;

  // Make both C1 maps unstable so noop() clears them from KNA before
  // EscapeAnalysis.
  new C1(false).unstable1 = 1;
  new C1(true).unstable2 = 1;

  function makeC1(cond, p, c) {
    return new C1(cond, p, c);
  }
  function read(o) {
    return o.g;
  }
  function test(cond, p) {
    const c = getBox().prop;
    const o = makeC1(cond, p, c);
    noop();
    return read(o);
  }

  %PrepareFunctionForOptimization(C1);
  %PrepareFunctionForOptimization(makeC1);
  %PrepareFunctionForOptimization(read);
  %PrepareFunctionForOptimization(test);

  assertEquals(1, read(new C2(f1)));
  assertEquals(2, read(new C2(f2)));
  assertEquals(42, read(new C1(false)));
  assertEquals(42, read(new C1(true)));
  assertEquals(42, test(false));
  assertEquals(42, test(true));

  %OptimizeFunctionOnNextCall(test);
  assertEquals(42, test(false));
  assertOptimized(test);
})();

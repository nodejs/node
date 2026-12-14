// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbofan

// Explicit super calls with arities 0, 1, and 3 when feedback holds an
// AllocationSite recorded via Reflect.construct with Array as new.target.
(function TestSuperWithAllocationSiteArities() {
  class A0 extends Array {
    constructor() { super(); }
    m() { return 10; }
  }
  class A1 extends Array {
    constructor(n) { super(n); }
    m() { return 20; }
  }
  class A3 extends Array {
    constructor(a, b, c) { super(a, b, c); }
    m() { return 30; }
  }

  for (const [Cls, args, expectedLen, expectedM] of [
    [A0, [], 0, 10],
    [A1, [3], 3, 20],
    [A3, [4, 5, 6], 3, 30],
  ]) {
    %PrepareFunctionForOptimization(Cls);
    const plain1 = Reflect.construct(Cls, args, Array);
    assertEquals(Array.prototype, Object.getPrototypeOf(plain1));
    assertFalse(plain1 instanceof Cls);

    %OptimizeFunctionOnNextCall(Cls);
    const plain2 = Reflect.construct(Cls, args, Array);
    assertOptimized(Cls);
    assertEquals(Array.prototype, Object.getPrototypeOf(plain2));
    assertEquals(expectedLen, plain2.length);

    const sub = new Cls(...args);
    assertUnoptimized(Cls);
    assertInstanceof(sub, Cls);
    assertInstanceof(sub, Array);
    assertEquals(Cls.prototype, Object.getPrototypeOf(sub));
    assertEquals(expectedLen, sub.length);
    assertEquals(expectedM, sub.m());

    // Subsequent calls and re-optimization after megamorphic transition work.
    %OptimizeFunctionOnNextCall(Cls);
    const sub2 = new Cls(...args);
    assertOptimized(Cls);
    assertInstanceof(sub2, Cls);
    assertEquals(Cls.prototype, Object.getPrototypeOf(sub2));
    const plain3 = Reflect.construct(Cls, args, Array);
    assertOptimized(Cls);
    assertEquals(Array.prototype, Object.getPrototypeOf(plain3));
  }
})();

// Default derived constructor using ConstructForwardAllArgs inlined into a
// caller where new.target is a known subclass constant while the constructor's
// own feedback slot holds an AllocationSite.
(function TestDefaultDerivedConstructorInlined() {
  class DefA extends Array {
    m() { return 42; }
  }
  function makeDefA(n) {
    return new DefA(n);
  }

  // Record DefA in makeDefA's Construct slot before DefA allocates its own
  // FeedbackVector.
  %PrepareFunctionForOptimization(makeDefA);
  assertInstanceof(makeDefA(3), DefA);

  // Allocate DefA's FeedbackVector and initialize its ConstructForwardAllArgs
  // slot to an AllocationSite.
  %PrepareFunctionForOptimization(DefA);
  assertEquals(Array.prototype,
               Object.getPrototypeOf(Reflect.construct(DefA, [3], Array)));
  assertEquals(Array.prototype,
               Object.getPrototypeOf(Reflect.construct(DefA, [3], Array)));

  %OptimizeFunctionOnNextCall(makeDefA);
  const o = makeDefA(3);
  assertOptimized(makeDefA);
  assertInstanceof(o, DefA);
  assertEquals(DefA.prototype, Object.getPrototypeOf(o));
  assertEquals(3, o.length);
  assertEquals(42, o.m());
})();

// Derived constructor using ConstructWithSpread inlined into a caller when the
// ConstructWithSpread slot holds an AllocationSite via Sparkplug.
(function TestSpreadArgumentsInlined() {
  class SpreadA extends Array {
    constructor() { super(...arguments); }
    m() { return 99; }
  }
  function makeSpreadA() {
    return new SpreadA(7, 8);
  }

  %PrepareFunctionForOptimization(makeSpreadA);
  assertInstanceof(makeSpreadA(), SpreadA);

  // Compile SpreadA to Sparkplug so ConstructWithSpread_Baseline records an
  // AllocationSite in SpreadA's feedback slot.
  %PrepareFunctionForOptimization(SpreadA);
  if (%IsSparkplugEnabled()) %CompileBaseline(SpreadA);
  Reflect.construct(SpreadA, [7, 8], Array);

  %OptimizeFunctionOnNextCall(makeSpreadA);
  const o = makeSpreadA();
  assertOptimized(makeSpreadA);
  assertInstanceof(o, SpreadA);
  assertEquals(SpreadA.prototype, Object.getPrototypeOf(o));
  assertEquals([7, 8], [...o]);
  assertEquals(99, o.m());
})();

// Multi-level subclass with in-object properties and Proxy new.target trap.
(function TestMultiLevelSubclassAndProxyNewTarget() {
  class Base extends Array {
    constructor(n) { super(n); }
  }
  class Sub extends Base {
    constructor(n) {
      super(n);
      this.p1 = 1.5;
      this.p2 = 'ok';
    }
  }

  %PrepareFunctionForOptimization(Sub);
  assertInstanceof(new Sub(2), Sub);

  %PrepareFunctionForOptimization(Base);
  Reflect.construct(Base, [2], Array);
  Reflect.construct(Base, [2], Array);

  %OptimizeFunctionOnNextCall(Sub);
  const s = new Sub(2);
  assertInstanceof(s, Sub);
  assertEquals(Sub.prototype, Object.getPrototypeOf(s));
  assertEquals(1.5, s.p1);
  assertEquals('ok', s.p2);

  %OptimizeFunctionOnNextCall(Sub);
  const s2 = new Sub(2);
  assertOptimized(Sub);
  assertInstanceof(s2, Sub);
  assertEquals(Sub.prototype, Object.getPrototypeOf(s2));
  assertEquals(1.5, s2.p1);
  assertEquals('ok', s2.p2);

  // Proxy new.target must still trigger the prototype get trap.
  class P extends Array {
    constructor(n) { super(n); }
  }
  %PrepareFunctionForOptimization(P);
  Reflect.construct(P, [2], Array);
  %OptimizeFunctionOnNextCall(P);
  Reflect.construct(P, [2], Array);
  assertOptimized(P);

  let prototypeGets = 0;
  const proxyNewTarget = new Proxy(P, {
    get(target, prop, receiver) {
      if (prop === 'prototype') prototypeGets++;
      return Reflect.get(target, prop, receiver);
    },
  });
  const po = Reflect.construct(P, [2], proxyNewTarget);
  assertUnoptimized(P);
  assertEquals(1, prototypeGets);
  assertInstanceof(po, P);
})();

// Negative controls with monomorphic non-Array and megamorphic feedback.
(function TestNegativeControls() {
  // Monomorphic non-Array new.target control.
  class B extends Array {
    constructor(n) { super(n); }
  }
  %PrepareFunctionForOptimization(B);
  Reflect.construct(B, [3], Object);
  %OptimizeFunctionOnNextCall(B);
  Reflect.construct(B, [3], Object);
  assertOptimized(B);
  assertInstanceof(new B(3), B);
  assertUnoptimized(B);
  %OptimizeFunctionOnNextCall(B);
  assertInstanceof(new B(3), B);
  assertOptimized(B);

  // Interleaved megamorphic feedback control.
  class C extends Array {
    constructor(n) { super(n); }
  }
  %PrepareFunctionForOptimization(C);
  new C(3);
  Reflect.construct(C, [3], Array);
  %OptimizeFunctionOnNextCall(C);
  assertInstanceof(new C(3), C);
  assertOptimized(C);
  assertEquals(Array.prototype,
               Object.getPrototypeOf(Reflect.construct(C, [3], Array)));
  assertOptimized(C);
})();

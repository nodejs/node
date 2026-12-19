// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis
// Flags: --maglev-verify-dominance

function makeClosure(x) {
  x = x + 1;
  return function() {
    return x;
  };
}

function nop() {}
%NeverOptimizeFunction(nop);

function opaque(v) {
  return v;
}
%NeverOptimizeFunction(opaque);

(function testElidedUnstableMapPolymorphicCall() {
  const fn1 = makeClosure(41);
  const fn2 = makeClosure(9);

  function Wrong(d) {
    this.a = 1;
    this.b = 1;
    // Same offsets as JSFunction::context_ / feedback_cell_ on compressed
    // builds.
    this.c = 1;
    this.d = d;
  }
  for (let i = 0; i < 20; i++) {
    new Wrong();
  }

  function m1_fn() {
    const fn = this.prop;
    return fn();
  }
  function m2_fn() {}

  function Box1() {}
  Box1.prototype = {m: m1_fn};
  const b1 = new Box1();
  b1.prop = fn1;

  function Box2() {}
  Box2.prototype = {m: m2_fn};
  // Transition Box2+{b} -> Box2+{b,x} so the {b} map is unstable.
  const b2 = new Box2();
  b2.b = 0;
  b2.x = 1;

  function helper(o) {
    nop();
    return o.m();
  }

  function foo(d) {
    b1.prop;
    const w = new Wrong(d);
    const box = new Box2();
    box.b = w;
    return helper(box);
  }

  %PrepareFunctionForOptimization(fn1);
  %PrepareFunctionForOptimization(Wrong);
  %PrepareFunctionForOptimization(Box2);
  %PrepareFunctionForOptimization(m1_fn);
  %PrepareFunctionForOptimization(m2_fn);
  %PrepareFunctionForOptimization(helper);
  %PrepareFunctionForOptimization(foo);

  for (let i = 0; i < 5; i++) {
    assertEquals(42, helper(b1));
    b1.prop = fn2;
    assertEquals(10, helper(b1));
    b1.prop = fn1;
  }
  assertEquals(undefined, foo());
  %OptimizeFunctionOnNextCall(foo);
  assertEquals(undefined, foo());
  assertOptimized(foo);
})();

(function testPolymorphicMapPhiOpaqueContext() {
  const fn1 = makeClosure(41);
  const fn2 = makeClosure(9);

  function Wrong(c, d) {
    this.a = 1;
    this.b = 1;
    this.c = c;
    this.d = d;
  }
  for (let i = 0; i < 20; i++) {
    new Wrong({}, {});
  }

  function m1_fn() {
    const fn = this.prop;
    return fn();
  }
  function m2_fn() {}

  function Box1() {}
  Box1.prototype = {m: m1_fn};
  const b1 = new Box1();
  b1.prop = fn1;

  function Box2() {}
  Box2.prototype = {m: m2_fn};
  const b2_no_x = new Box2();
  b2_no_x.b = {};
  const b2_x = new Box2();
  b2_x.b = {};
  b2_x.x = 1;

  function helper(o) {
    nop();
    return o.m();
  }

  function foo(d, flag) {
    b1.prop;
    const c = opaque({});
    const w = new Wrong(c, d);
    const box = new Box2();
    box.b = w;
    if (flag) {
      box.x = 1;
    }
    return helper(box);
  }

  %PrepareFunctionForOptimization(fn1);
  %PrepareFunctionForOptimization(Wrong);
  %PrepareFunctionForOptimization(Box2);
  %PrepareFunctionForOptimization(m1_fn);
  %PrepareFunctionForOptimization(m2_fn);
  %PrepareFunctionForOptimization(helper);
  %PrepareFunctionForOptimization(foo);

  for (let i = 0; i < 5; i++) {
    assertEquals(42, helper(b1));
    b1.prop = fn2;
    assertEquals(10, helper(b1));
    b1.prop = fn1;
    assertEquals(undefined, helper(b2_no_x));
    assertEquals(undefined, helper(b2_x));
  }
  assertEquals(undefined, foo({}, false));
  assertEquals(undefined, foo({}, true));
  %OptimizeFunctionOnNextCall(foo);
  assertEquals(undefined, foo({}, false));
  assertEquals(undefined, foo({}, true));
  assertOptimized(foo);
})();

(function testDirectPolymorphicMapPhiOpaqueContext() {
  function makeMutableClosure(val) {
    var slot = val;
    function get() {
      return slot;
    }
    function set(v) {
      slot = v;
    }
    return [get, set];
  }

  function Wrong(c, d, flag) {
    this.a = 1;
    this.b = 1;
    // Same offsets as JSFunction::context_ / feedback_cell_ on compressed
    // builds.
    this.c = c;
    this.d = d;
    // Exceed eager inlining budget so Wrong is inlined by MaglevInliner
    // after helper's polymorphic call has been built.
    let s = 0;
    s += flag ? 1 : 2;
    s += flag ? 3 : 4;
    s += flag ? 5 : 6;
    s += flag ? 7 : 8;
    s += flag ? 9 : 10;
    this.a = s;
  }

  function m1() {
    return this();
  }
  function m2() {}

  Function.prototype.m_596251573 = m1;
  Wrong.prototype.m_596251573 = m2;

  try {
    function helper(o) {
      nop();
      return o.m_596251573();
    }

    const [fn1, set1] = makeMutableClosure(1);
    const [fn2, set2] = makeMutableClosure(2);
    set1(10);
    set2(20);
    const w1 = new Wrong({}, {}, false);
    const w2 = new Wrong({}, {}, true);
    w2.x = 1;

    %PrepareFunctionForOptimization(fn1);
    %PrepareFunctionForOptimization(m1);
    %PrepareFunctionForOptimization(m2);
    %PrepareFunctionForOptimization(helper);
    for (let i = 0; i < 5; i++) {
      assertEquals(10, helper(fn1));
      assertEquals(20, helper(fn2));
      assertEquals(undefined, helper(w1));
      assertEquals(undefined, helper(w2));
    }

    function foo(d, flag) {
      const c = opaque({});
      const w = new Wrong(c, d, flag);
      if (flag) w.x = 1;
      return helper(w);
    }

    %PrepareFunctionForOptimization(Wrong);
    %PrepareFunctionForOptimization(foo);
    assertEquals(undefined, foo({}, false));
    assertEquals(undefined, foo({}, true));
    %OptimizeFunctionOnNextCall(foo);
    assertEquals(undefined, foo({}, false));
    assertEquals(undefined, foo({}, true));
    assertOptimized(foo);
  } finally {
    delete Function.prototype.m_596251573;
  }
})();

(function testDeadContextStoreElidedValue() {
  function makeMutableClosure(val) {
    var slot = val;
    function set(v) {
      slot = v;
      slot = 2;
    }
    return set;
  }

  function Wrong(c, d, flag) {
    this.a = 1;
    this.b = 1;
    // Same offsets as JSFunction::context_ / feedback_cell_ on compressed
    // builds.
    this.c = c;
    this.d = d;
    // Exceed eager inlining budget so Wrong is inlined by MaglevInliner
    // after helper's polymorphic call has been built.
    let s = 0;
    s += flag ? 1 : 2;
    s += flag ? 3 : 4;
    s += flag ? 5 : 6;
    s += flag ? 7 : 8;
    s += flag ? 9 : 10;
    this.a = s;
  }

  function m1() {
    const v = {y: 1};
    return this(v);
  }
  function m2() {}

  Function.prototype.m_596251573_dom = m1;
  Wrong.prototype.m_596251573_dom = m2;

  try {
    function helper(o) {
      nop();
      return o.m_596251573_dom();
    }

    const fn1 = makeMutableClosure(1);
    const fn2 = makeMutableClosure(2);
    const w1 = new Wrong({z: 1}, {}, false);
    const w2 = new Wrong({z: 1}, {}, true);
    w2.x = 1;

    %PrepareFunctionForOptimization(fn1);
    %PrepareFunctionForOptimization(m1);
    %PrepareFunctionForOptimization(m2);
    %PrepareFunctionForOptimization(helper);
    for (let i = 0; i < 5; i++) {
      helper(fn1);
      helper(fn2);
      helper(w1);
      helper(w2);
    }

    function foo(d, flag) {
      const c = {z: 1};
      const w = new Wrong(c, d, flag);
      if (flag) w.x = 1;
      return helper(w);
    }

    %PrepareFunctionForOptimization(Wrong);
    %PrepareFunctionForOptimization(foo);
    assertEquals(undefined, foo({}, false));
    assertEquals(undefined, foo({}, true));
    %OptimizeFunctionOnNextCall(foo);
    assertEquals(undefined, foo({}, false));
    assertEquals(undefined, foo({}, true));
    assertOptimized(foo);
  } finally {
    delete Function.prototype.m_596251573_dom;
  }
})();

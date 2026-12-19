// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --single-assignment-var-is-initializer

// Returns a fresh function that calls {get}, optimized with {get} inlined so
// that loads from {get}'s context see a constant context.
let callerId = 0;
function optimizedCaller(get, maglev) {
  // Unique source so that the compilation cache does not share feedback.
  const use = new Function('g', `return g(); // ${callerId++}`);
  // Inlining requires a feedback vector.
  %EnsureFeedbackVectorForFunction(get);
  %PrepareFunctionForOptimization(use);
  use(get);
  use(get);
  if (maglev) {
    %OptimizeMaglevOnNextCall(use);
  } else {
    %OptimizeFunctionOnNextCall(use);
  }
  use(get);
  return use;
}

function forBothTiers(f) {
  f(false);
  f(true);
}

// The single assignment happens after an inner closure observed undefined,
// both in the interpreter and in optimized code.
forBothTiers((maglev) => {
  function* gen(o) {
    var A;
    var get = () => A;
    yield get;
    A = o;
    yield get;
  }
  const o = {};
  const it = gen(o);
  const get = it.next().value;
  assertEquals(undefined, get());
  const use = optimizedCaller(get, maglev);
  assertEquals(undefined, use(get));
  assertSame(get, it.next().value);
  assertSame(o, get());
  assertSame(o, use(get));
});

// The value is folded once assigned.
forBothTiers((maglev) => {
  function make(o) {
    var A;
    A = o;
    return () => A;
  }
  const o = {};
  const get = make(o);
  const use = optimizedCaller(get, maglev);
  assertSame(o, use(get));
});

// Reads before and after the assignment in the declaring function.
forBothTiers((maglev) => {
  function readTwice(o) {
    var A;
    var get = () => A;
    var before = get();
    A = o;
    return [before, get(), A];
  }
  %PrepareFunctionForOptimization(readTwice);
  const o1 = {}, o2 = {}, o3 = {};
  assertEquals([undefined, o1, o1], readTwice(o1));
  assertEquals([undefined, o2, o2], readTwice(o2));
  if (maglev) {
    %OptimizeMaglevOnNextCall(readTwice);
  } else {
    %OptimizeFunctionOnNextCall(readTwice);
  }
  assertEquals([undefined, o3, o3], readTwice(o3));
});

// A hoisted function declaration reads the variable before the assignment.
forBothTiers((maglev) => {
  function hoisted(o) {
    var before = get();
    A = o;
    return [before, get()];
    var A;
    function get() {
      return A;
    }
  }
  %PrepareFunctionForOptimization(hoisted);
  const o1 = {}, o2 = {}, o3 = {};
  assertEquals([undefined, o1], hoisted(o1));
  assertEquals([undefined, o2], hoisted(o2));
  if (maglev) {
    %OptimizeMaglevOnNextCall(hoisted);
  } else {
    %OptimizeFunctionOnNextCall(hoisted);
  }
  assertEquals([undefined, o3], hoisted(o3));
});

// Conditional assignment, try/finally, switch and labeled blocks.
forBothTiers((maglev) => {
  function* gen(c, o) {
    var A, B, C, D;
    var get = () => [A, B, C, D];
    yield get;
    if (c) A = o;
    try {
      if (c) throw 0;
    } catch (e) {
    } finally {
      B = o;
    }
    switch (c) {
      case true:
        C = o;
        break;
      default:
    }
    l: {
      if (!c) break l;
      D = o;
    }
    yield get;
  }
  for (const c of [true, false]) {
    const o = {};
    const it = gen(c, o);
    const get = it.next().value;
    const use = optimizedCaller(get, maglev);
    assertEquals([undefined, undefined, undefined, undefined], use(get));
    it.next();
    const expected = c ? [o, o, o, o] : [undefined, o, undefined, undefined];
    assertEquals(expected, get());
    assertEquals(expected, use(get));
  }
});

// Generators and async functions as declaring functions.
forBothTiers((maglev) => {
  async function make(o) {
    var A;
    await 0;
    A = o;
    return () => A;
  }
  const o = {};
  let get;
  make(o).then((g) => get = g);
  %PerformMicrotaskCheckpoint();
  const use = optimizedCaller(get, maglev);
  assertSame(o, use(get));
});

// The following cases must stay maybe-assigned. Each yields {get} after the
// first write and expects to observe the second write through code that was
// optimized in between.
function checkSecondWrite(gen, maglev) {
  // Pass an argument so that a sloppy arguments object maps it.
  const it = gen(-1);
  const get = it.next().value;
  assertEquals(0, get());
  const use = optimizedCaller(get, maglev);
  assertEquals(0, use(get));
  it.next();
  assertEquals(1, get());
  assertEquals(1, use(get));
}

forBothTiers((maglev) => {
  // Assignment in a loop.
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    for (var i = 0; i < 2; i++) {
      A = i;
      yield get;
    }
  }, maglev);
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    var i = 0;
    while (true) {
      A = i++;
      yield get;
    }
  }, maglev);
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    for (var i = 0; i < 2; A = i) {
      if (i++ == 0) A = 0;
      yield get;
    }
  }, maglev);
  // Initializer and assignment.
  checkSecondWrite(function*() {
    var A = 0;
    var get = () => A;
    yield get;
    A = 1;
    yield get;
  }, maglev);
  // Two assignments.
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    A = 0;
    yield get;
    A = 1;
    yield get;
  }, maglev);
  // Assignment from an inner function.
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    var set = (v) => {
      A = v;
    };
    set(0);
    yield get;
    set(1);
    yield get;
  }, maglev);
  // Assignment in an arrow parameter initializer.
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    var set = (v, x = (A = v)) => x;
    set(0);
    yield get;
    set(1);
    yield get;
  }, maglev);
  // Assignment in a class field initializer.
  checkSecondWrite(function*() {
    var A;
    var i = 0;
    var get = () => A;
    class C {
      f = (A = i++);
    }
    new C();
    yield get;
    new C();
    yield get;
  }, maglev);
  // Compound assignment and increment.
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    A = -1;
    A += 1;
    yield get;
    A++;
    yield get;
  }, maglev);
  // Destructuring assignment with a default.
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    [A = 0] = [];
    yield get;
    [A = 0] = [1];
    yield get;
  }, maglev);
  // A function declaration initializes the variable first.
  checkSecondWrite(function*() {
    var get = () => typeof A == 'function' ? 0 : A;
    yield get;
    A = 1;
    yield get;
    var A;
    function A() {}
  }, maglev);
  // Redeclaration.
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    A = 0;
    yield get;
    var A = 1;
    yield get;
  }, maglev);
  // Direct eval.
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    A = 0;
    yield get;
    eval('A = 1');
    yield get;
  }, maglev);
  // Direct eval in an inner function.
  checkSecondWrite(function*() {
    var A;
    var get = () => A;
    var set = (v) => eval('A = v');
    A = 0;
    yield get;
    set(1);
    yield get;
  }, maglev);
});

// Sloppy-mode cases that must stay maybe-assigned.
forBothTiers((maglev) => {
  // Assignment through with.
  checkSecondWrite(new Function(`return function*() {
    var A;
    var get = () => A;
    A = 0;
    yield get;
    with ({}) { A = 1; }
    yield get;
  }`)(), maglev);
  // Parameter with the same name, aliased through the arguments object.
  checkSecondWrite(new Function(`return function*(A) {
    var A;
    var get = () => A;
    var args = arguments;
    A = 0;
    yield get;
    args[0] = 1;
    yield get;
  }`)(), maglev);
  // Annex B function in block.
  checkSecondWrite(new Function(`return function*() {
    var A;
    var get = () => typeof A == 'function' ? 1 : A;
    A = 0;
    yield get;
    { function A() {} }
    yield get;
  }`)(), maglev);
});

// Lazily compiled declaring functions inside a lazily compiled function.
(function() {
  function outer() {
    function make(o) {
      var A;
      var get = () => A;
      var inner = () => {
        A = 2;
      };
      A = o;
      return [get, inner];
    }
    return make;
  }
  const [get, inner] = outer()(1);
  const use = optimizedCaller(get, false);
  assertEquals(1, use(get));
  inner();
  assertEquals(2, get());
  assertEquals(2, use(get));
})();

// A read before the single assignment must not be reused for a read after it.
(function() {
  function compare(o) {
    var A;
    var get = () => A;
    var x = A;
    A = o;
    return x === A;
  }
  assertFalse(compare(1));
  function reload(o) {
    var A;
    var get = () => A;
    var x = A;
    A = o;
    var y = x;
    return A;
  }
  assertEquals(1, reload(1));
})();

// The same with an initializer.
(function() {
  function compare(o) {
    var get = () => A;
    var x = A;
    var A = o;
    return x === A;
  }
  assertFalse(compare(1));
  function reload(o) {
    var get = () => A;
    var x = A;
    var A = o;
    var y = x;
    return A;
  }
  assertEquals(1, reload(1));
})();

// The same from an inner function, where the write happens during a call that
// resumes the declaring generator.
(function() {
  let it;
  function* withInitializer() {
    var compare = function() {
      var x = a;
      it.next();
      return x === a;
    };
    yield compare;
    var a = 1;
    yield;
  }
  it = withInitializer();
  assertFalse(it.next().value());

  function* withAssignment() {
    var a;
    var compare = function() {
      var x = a;
      it.next();
      return x === a;
    };
    yield compare;
    a = 1;
    yield;
  }
  it = withAssignment();
  assertFalse(it.next().value());
})();

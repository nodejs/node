// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const nonSmi = { valueOf() { return 0; } };

// Variant 1: Inlined sloppy function parameter escaped via g.arguments.
(function testInlinedParam() {
  function mutate() {
    g.arguments[0].lastIndex = nonSmi;
  }
  %NeverOptimizeFunction(mutate);

  function g(re) {
    mutate();
    return re.test("a");
  }
  function f() {
    const re = /a/g;
    return g(re);
  }

  %PrepareFunctionForOptimization(g);
  %PrepareFunctionForOptimization(f);
  assertTrue(f());
  assertTrue(f());
  %OptimizeFunctionOnNextCall(f);
  assertTrue(f());
})();

// Variant 2: Arg-count mismatch (InlinedArgumentsDeoptFrame) escaped via
// g.arguments.
(function testInlinedArgumentsMismatch() {
  function mutate() {
    g.arguments[0].lastIndex = nonSmi;
  }
  %NeverOptimizeFunction(mutate);

  function g() {
    mutate();
  }
  function f() {
    const re = /a/g;
    g(re);
    return re.test("a");
  }

  %PrepareFunctionForOptimization(g);
  %PrepareFunctionForOptimization(f);
  assertTrue(f());
  assertTrue(f());
  %OptimizeFunctionOnNextCall(f);
  assertTrue(f());
})();

// Variant 3: Non-inlined sloppy function overwriting its parameter register,
// then escaped via f.arguments.
(function testTopLevelParamOverwrite() {
  function mutate() {
    f.arguments[0].lastIndex = nonSmi;
  }
  %NeverOptimizeFunction(mutate);

  function f(x) {
    x = /a/g;
    mutate();
    return x.test("a");
  }

  %PrepareFunctionForOptimization(f);
  assertTrue(f(0));
  assertTrue(f(0));
  %OptimizeFunctionOnNextCall(f);
  assertTrue(f(0));
})();

// Variant 4: Non-sloppy-normal inlined function reading arguments via
// Runtime::kNewSloppyArguments (GetCallerArguments).
(function testInlinedAsyncDuplicateParamsArguments() {
  function mutate(args) {
    args[2].lastIndex = nonSmi;
  }
  %NeverOptimizeFunction(mutate);

  async function g(a, a) {
    mutate(arguments);
  }
  function f() {
    const re = /a/g;
    g(0, 1.1, re);
    return re.test("a");
  }

  %PrepareFunctionForOptimization(g);
  %PrepareFunctionForOptimization(f);
  assertTrue(f());
  assertTrue(f());
  %OptimizeFunctionOnNextCall(f);
  assertTrue(f());
})();

// Variant 5: Array spread forwarding must not read stale elements after a
// sloppy callee mutates the array via g.arguments.
(function testSpreadArrayMutatedViaSloppyArguments() {
  function mutate() {
    g.arguments[0][0] = 42;
  }
  %NeverOptimizeFunction(mutate);

  function sum(a, b) {
    return a + b;
  }
  function g(arr) {
    mutate();
  }
  function f() {
    const arr = [1, 2];
    g(arr);
    const res = sum(...arr);
    return [res, arr];
  }

  %PrepareFunctionForOptimization(sum);
  %PrepareFunctionForOptimization(g);
  %PrepareFunctionForOptimization(f);
  assertEquals(44, f()[0]);
  assertEquals(44, f()[0]);
  %OptimizeFunctionOnNextCall(f);
  assertEquals(44, f()[0]);
})();

// Variant 6: Parameter of the outer function escaped via f.arguments from
// within an inlined callee.
(function testParentFrameParam() {
  function mutate() {
    f.arguments[0].lastIndex = nonSmi;
  }
  %NeverOptimizeFunction(mutate);

  function g() {
    mutate();
    mutate();
  }
  function f(x) {
    x = /a/g;
    g();
    return x.test("a");
  }

  %PrepareFunctionForOptimization(g);
  %PrepareFunctionForOptimization(f);
  assertTrue(f(0));
  assertTrue(f(0));
  %OptimizeFunctionOnNextCall(f);
  assertTrue(f(0));
})();

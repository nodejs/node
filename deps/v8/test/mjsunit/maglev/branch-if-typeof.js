// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax

const undet = %GetUndetectable();
const values = [
  0,
  42,
  1.5,
  -0,
  NaN,
  "",
  "abc",
  Symbol("s"),
  true,
  false,
  0n,
  123n,
  undefined,
  null,
  undet,
  () => {},
  function() {},
  Function.prototype.bind.call(undet),
  new Proxy(() => {}, {}),
  new Proxy({}, {}),
  new Proxy(undet, {}),
  {},
  [],
  new String("x"),
];

function checkAll(tag, pos, neg, loop) {
  const expected = values.map(v => typeof v === tag);
  %PrepareFunctionForOptimization(pos);
  %PrepareFunctionForOptimization(neg);
  %PrepareFunctionForOptimization(loop);
  for (const v of values) {
    pos(v);
    neg(v);
    loop(v);
  }
  %OptimizeFunctionOnNextCall(pos);
  %OptimizeFunctionOnNextCall(neg);
  %OptimizeFunctionOnNextCall(loop);
  for (let i = 0; i < values.length; i++) {
    assertEquals(expected[i] ? 1 : 2, pos(values[i]), `${tag} pos [${i}]`);
    assertEquals(expected[i] ? 2 : 1, neg(values[i]), `${tag} neg [${i}]`);
    assertEquals(expected[i] ? 3 : 0, loop(values[i]), `${tag} loop [${i}]`);
  }
}

checkAll("number",
  x => (typeof x === "number" ? 1 : 2),
  x => (typeof x !== "number" ? 1 : 2),
  x => { let s = 0; for (let i = 0; i < 3; i++) if (typeof x === "number") s++; return s; });
checkAll("string",
  x => (typeof x === "string" ? 1 : 2),
  x => (typeof x !== "string" ? 1 : 2),
  x => { let s = 0; for (let i = 0; i < 3; i++) if (typeof x === "string") s++; return s; });
checkAll("symbol",
  x => (typeof x === "symbol" ? 1 : 2),
  x => (typeof x !== "symbol" ? 1 : 2),
  x => { let s = 0; for (let i = 0; i < 3; i++) if (typeof x === "symbol") s++; return s; });
checkAll("boolean",
  x => (typeof x === "boolean" ? 1 : 2),
  x => (typeof x !== "boolean" ? 1 : 2),
  x => { let s = 0; for (let i = 0; i < 3; i++) if (typeof x === "boolean") s++; return s; });
checkAll("bigint",
  x => (typeof x === "bigint" ? 1 : 2),
  x => (typeof x !== "bigint" ? 1 : 2),
  x => { let s = 0; for (let i = 0; i < 3; i++) if (typeof x === "bigint") s++; return s; });
checkAll("undefined",
  x => (typeof x === "undefined" ? 1 : 2),
  x => (typeof x !== "undefined" ? 1 : 2),
  x => { let s = 0; for (let i = 0; i < 3; i++) if (typeof x === "undefined") s++; return s; });
checkAll("function",
  x => (typeof x === "function" ? 1 : 2),
  x => (typeof x !== "function" ? 1 : 2),
  x => { let s = 0; for (let i = 0; i < 3; i++) if (typeof x === "function") s++; return s; });
checkAll("object",
  x => (typeof x === "object" ? 1 : 2),
  x => (typeof x !== "object" ? 1 : 2),
  x => { let s = 0; for (let i = 0; i < 3; i++) if (typeof x === "object") s++; return s; });

// Optimizer-side folding after inlining narrows the operand type.
(function testFoldAfterInlining() {
  function isStr(x) {
    return typeof x === "string" ? 10 : 20;
  }
  function caller(flag) {
    return isStr(flag ? "hi" : "yo") + isStr(flag ? 1 : 2) +
           isStr(flag ? "ok" : null);
  }
  %PrepareFunctionForOptimization(isStr);
  %PrepareFunctionForOptimization(caller);
  // Warm up isStr polymorphically so it stays a BranchIfTypeOf before inlining.
  for (const v of values) isStr(v);
  assertEquals(40, caller(true));
  assertEquals(50, caller(false));
  %OptimizeFunctionOnNextCall(caller);
  assertEquals(40, caller(true));
  assertEquals(50, caller(false));
})();

// Optimizer-side fusion of TestTypeOf feeding BranchIfRootConstant.
(function testFuseInOptimizer() {
  function rawIsStr(x) {
    return typeof x === "string";
  }
  function caller(x) {
    return rawIsStr(x) ? "yes" : "no";
  }
  %PrepareFunctionForOptimization(rawIsStr);
  %PrepareFunctionForOptimization(caller);
  for (const v of values) {
    rawIsStr(v);
    caller(v);
  }
  %OptimizeFunctionOnNextCall(caller);
  for (const v of values) {
    assertEquals(typeof v === "string" ? "yes" : "no", caller(v));
  }
})();

// Negated TestTypeOf and materialised reuse (TestTypeOf still live alongside branch).
(function testReuseAndNegation() {
  function f(x) {
    const b = typeof x === "string";
    return [b, b ? 1 : 0, !b ? 2 : 3];
  }
  %PrepareFunctionForOptimization(f);
  for (const v of values) f(v);
  %OptimizeFunctionOnNextCall(f);
  for (const v of values) {
    const b = typeof v === "string";
    assertEquals([b, b ? 1 : 0, !b ? 2 : 3], f(v));
  }
})();

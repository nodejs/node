// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev
// Flags: --max-maglev-eager-inlined-bytecode-size=0
// Flags: --max-maglev-inlined-bytecode-size-small=0
// Flags: --maglev-non-eager-inlining

// Setting eager/small inline sizes to 0 forces all helpers below to be inlined
// non-eagerly so MaglevGraphOptimizer reduces exposed calls, fuses
// BranchIfRootConstant(Float64IsNan) for both true and false comparisons, and
// folds constant Float64IsNan and BranchIfFloat64IsNan nodes.

function getNumberIsFinite() { return Number.isFinite; }
function getNumberIsNaN() { return Number.isNaN; }
function getGlobalIsFinite() { return isFinite; }
function getGlobalIsNaN() { return isNaN; }

function getFiniteDouble() { return 1.5; }
function getNaNDouble() { return NaN; }
function getInfDouble() { return Infinity; }

function callPoly(fn, x) {
  return fn(x);
}

for (const helper of [
  getNumberIsFinite,
  getNumberIsNaN,
  getGlobalIsFinite,
  getGlobalIsNaN,
  getFiniteDouble,
  getNaNDouble,
  getInfDouble,
  callPoly,
]) {
  %PrepareFunctionForOptimization(helper);
}

// Make callPoly's Call IC megamorphic so graph building emits generic Call
// nodes that MaglevGraphOptimizer::VisitCall reduces once fn becomes constant.
callPoly(Number.isFinite, 1.5);
callPoly(Number.isNaN, 1.5);
callPoly(isFinite, 1.5);
callPoly(isNaN, 1.5);
callPoly(x => x === 0, 1.5);

function testPostInliningNumberIsFinite(a, b, s) {
  const fn = getNumberIsFinite();
  const x = a + b;
  const r = callPoly(fn, x);
  let mask = 0;
  if (r) mask |= 1;
  if (r === false) mask |= 2;
  return [
    callPoly(fn, a | 0),
    r,
    callPoly(fn, NaN),
    callPoly(fn, Infinity),
    callPoly(fn, s),
    mask,
  ];
}

function testPostInliningNumberIsNaN(a, b, s) {
  const fn = getNumberIsNaN();
  const x = a + b;
  const r = callPoly(fn, x);
  let mask = 0;
  if (r) mask |= 1;
  if (r === false) mask |= 2;
  return [
    callPoly(fn, a | 0),
    r,
    callPoly(fn, NaN),
    callPoly(fn, Infinity),
    callPoly(fn, s),
    mask,
  ];
}

function testPostInliningGlobalIsFinite(a, b, n) {
  const fn = getGlobalIsFinite();
  const x = a + b;
  const r = callPoly(fn, x);
  let mask = 0;
  if (r) mask |= 1;
  if (r === false) mask |= 2;
  return [
    callPoly(fn, a | 0),
    r,
    callPoly(fn, NaN),
    callPoly(fn, Infinity),
    callPoly(fn, n),
    mask,
  ];
}

function testPostInliningGlobalIsNaN(a, b, n) {
  const fn = getGlobalIsNaN();
  const x = a + b;
  const r = callPoly(fn, x);
  let mask = 0;
  if (r) mask |= 1;
  if (r === false) mask |= 2;
  return [
    callPoly(fn, a | 0),
    r,
    callPoly(fn, NaN),
    callPoly(fn, Infinity),
    callPoly(fn, n),
    mask,
  ];
}

function testFoldFloat64IsNanValues() {
  // Arithmetic keeps the input Float64 during initial graph building so
  // Float64IsNan is emitted and then folded by VisitFloat64IsNan after
  // non-eager inlining exposes the constant doubles.
  const fin = getFiniteDouble() + 0.0;
  const nan = getNaNDouble() + 0.0;
  const inf = getInfDouble() + 0.0;
  return [
    Number.isFinite(fin),
    Number.isFinite(nan),
    Number.isFinite(inf),
    Number.isNaN(fin),
    Number.isNaN(nan),
    Number.isNaN(inf),
  ];
}

function testFoldBranchIfFloat64IsNan() {
  const fin = getFiniteDouble() + 0.0;
  const nan = getNaNDouble() + 0.0;
  const inf = getInfDouble() + 0.0;
  let mask = 0;
  if (Number.isFinite(fin)) mask |= 1;
  if (Number.isFinite(nan)) mask |= 2;
  if (Number.isFinite(inf)) mask |= 4;
  if (Number.isNaN(fin)) mask |= 8;
  if (Number.isNaN(nan)) mask |= 16;
  if (Number.isNaN(inf)) mask |= 32;
  return mask;
}

const fns = [
  testPostInliningNumberIsFinite,
  testPostInliningNumberIsNaN,
  testPostInliningGlobalIsFinite,
  testPostInliningGlobalIsNaN,
  testFoldFloat64IsNanValues,
  testFoldBranchIfFloat64IsNan,
];

for (const fn of fns) {
  %PrepareFunctionForOptimization(fn);
}

function runAll() {
  assertEquals([true, true, false, false, false, 1],
               testPostInliningNumberIsFinite(7, 3.0, "42"));
  assertEquals([true, false, false, false, false, 2],
               testPostInliningNumberIsFinite(7, Infinity, "42"));

  assertEquals([false, false, true, false, false, 2],
               testPostInliningNumberIsNaN(7, 3.0, "abc"));
  assertEquals([false, true, true, false, false, 1],
               testPostInliningNumberIsNaN(7, NaN, "abc"));

  assertEquals([true, true, false, false, true, 1],
               testPostInliningGlobalIsFinite(7, 3.0, null));
  assertEquals([true, false, false, false, false, 2],
               testPostInliningGlobalIsFinite(7, Infinity, undefined));

  assertEquals([false, false, true, false, false, 2],
               testPostInliningGlobalIsNaN(7, 3.0, true));
  assertEquals([false, true, true, false, true, 1],
               testPostInliningGlobalIsNaN(7, NaN, undefined));

  assertEquals([true, false, false, false, true, false],
               testFoldFloat64IsNanValues());
  assertEquals(1 | 16, testFoldBranchIfFloat64IsNan());
}

runAll();
runAll();

for (const fn of fns) {
  %OptimizeMaglevOnNextCall(fn);
}

runAll();

for (const fn of fns) {
  assertMaglevved(fn);
}

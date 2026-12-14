// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --expose-gc
// Flags: --verify-heap

// Generator suspend and resume in Maglev code: the generator object register
// is not cleared on resume and only stored at the initial yield, across loops,
// tier changes, deopts, OSR and GCs.

function* rangeGen(lowerbound, upperbound, step = 1) {
  let fixed_step = step > 0 ? step : -step;
  let lo = lowerbound;
  let hi = upperbound;
  for (let i = lo; i <= hi; i += fixed_step) {
    yield i;
  }
}
%PrepareFunctionForOptimization(rangeGen);
assertEquals([1, 2, 3, 4, 5], [...rangeGen(1, 5)]);
assertEquals([2, 4, 6], [...rangeGen(2, 6, 2)]);
%OptimizeMaglevOnNextCall(rangeGen);
assertEquals([1, 2, 3, 4, 5], [...rangeGen(1, 5)]);
assertTrue(isMaglevved(rangeGen));

// Heap object locals survive GC across yields.
function* heapInvariantGen(a, b, tag) {
  let obj1 = {v: a};
  let obj2 = {v: b};
  for (let i = 0; i < 4; i++) {
    yield obj1.v + obj2.v + i + ":" + tag;
  }
}
%PrepareFunctionForOptimization(heapInvariantGen);
for (let k = 0; k < 3; k++) [...heapInvariantGen(1, 2, "a")];
%OptimizeMaglevOnNextCall(heapInvariantGen);
{
  let g = heapInvariantGen(10, 20, "m");
  assertEquals("30:m", g.next().value);
  gc();
  assertEquals("31:m", g.next().value);
  gc();
  assertEquals("32:m", g.next().value);
  assertEquals("33:m", g.next().value);
  assertEquals({value: undefined, done: true}, g.next());
}

// Nested loops, labeled continue outer, and try/catch/finally.
function* continueOuterGen() {
  let i = 0;
  let outerInv = {base: 100};
  outer: while (i < 3) {
    i++;
    let innerInv = {v: i * 10};
    let j = 0;
    while (j < 3) {
      j++;
      if (j === 2) continue outer;
      yield outerInv.base + innerInv.v + j;
    }
  }
}
%PrepareFunctionForOptimization(continueOuterGen);
for (let k = 0; k < 3; k++) [...continueOuterGen()];
%OptimizeMaglevOnNextCall(continueOuterGen);
assertEquals([111, 121, 131], [...continueOuterGen()]);

// Deopt on final iteration before loop exit followed by another yield.
let shouldDeopt = false;
function maybeDeopt(x) {
  if (shouldDeopt) %DeoptimizeFunction(deoptFinalIterThenYield);
  return x;
}
%NeverOptimizeFunction(maybeDeopt);

function* deoptFinalIterThenYield(n) {
  let inv = {tag: 50};
  for (let i = 0; i < n; i++) {
    yield inv.tag + i;
    maybeDeopt(i);
  }
  yield "after";
  return "done";
}
%PrepareFunctionForOptimization(deoptFinalIterThenYield);
for (let k = 0; k < 3; k++) {
  let g = deoptFinalIterThenYield(2);
  g.next(); g.next(); g.next(); g.next();
}
{
  %OptimizeMaglevOnNextCall(deoptFinalIterThenYield);
  let g = deoptFinalIterThenYield(3);
  assertEquals(50, g.next().value);
  assertEquals(51, g.next().value);
  assertEquals(52, g.next().value);
  shouldDeopt = true;
  assertEquals("after", g.next().value);
  shouldDeopt = false;
  gc();
  assertEquals({value: "done", done: true}, g.next());
}

// Deoptimize while suspended in optimized code. The interpreter then restores
// the generator object register from a slot that only the initial yield stored.
function* deoptWhileSuspended(n) {
  let inv = {x: 1};
  for (let i = 0; i < n; i++) {
    yield i + inv.x;
  }
}
%PrepareFunctionForOptimization(deoptWhileSuspended);
for (let k = 0; k < 3; k++) [...deoptWhileSuspended(3)];
%OptimizeMaglevOnNextCall(deoptWhileSuspended);
{
  let g = deoptWhileSuspended(5);
  assertEquals(1, g.next().value);
  assertEquals(2, g.next().value);
  %DeoptimizeFunction(deoptWhileSuspended);
  assertEquals(3, g.next().value);
  gc();
  assertEquals(4, g.next().value);
  assertEquals(5, g.next().value);
  assertEquals({value: undefined, done: true}, g.next());
}
// Same, with the generator created and first resumed in the interpreter.
{
  %PrepareFunctionForOptimization(deoptWhileSuspended);
  let g = deoptWhileSuspended(6);
  assertEquals(1, g.next().value);
  assertEquals(2, g.next().value);
  %OptimizeMaglevOnNextCall(deoptWhileSuspended);
  assertEquals(3, g.next().value);
  assertEquals(4, g.next().value);
  %DeoptimizeFunction(deoptWhileSuspended);
  assertEquals(5, g.next().value);
  assertEquals(6, g.next().value);
  assertEquals({value: undefined, done: true}, g.next());
}

// Sloppy eval, deoptimized while suspended.
function* sloppyEvalGen(n) {
  eval("var inv = {x: 1}");
  for (let i = 0; i < n; i++) {
    yield i + inv.x;
  }
}
%PrepareFunctionForOptimization(sloppyEvalGen);
for (let k = 0; k < 3; k++) [...sloppyEvalGen(3)];
%OptimizeMaglevOnNextCall(sloppyEvalGen);
{
  let g = sloppyEvalGen(5);
  assertEquals(1, g.next().value);
  assertEquals(2, g.next().value);
  assertTrue(isMaglevved(sloppyEvalGen));
  gc();
  assertEquals(3, g.next().value);
  %DeoptimizeFunction(sloppyEvalGen);
  gc();
  assertEquals(4, g.next().value);
  assertEquals(5, g.next().value);
  assertEquals({value: undefined, done: true}, g.next());
}

// OSR inside a generator loop (non-yield inner loop + yield outer loop).
function* osrGenerator(n) {
  let inv = {scale: 3};
  for (let i = 0; i < n; i++) {
    let sum = 0;
    for (let j = 0; j < 3; j++) {
      if (j === 1) {
        %OptimizeOsr();
        %WaitForBackgroundOptimization();
        %FinalizeOptimization();
      }
      sum += j;
    }
    yield sum + inv.scale + i;
  }
}
%PrepareFunctionForOptimization(osrGenerator);
{
  let res = [...osrGenerator(3)];
  assertEquals([6, 7, 8], res);
}

// A local that is dead after the loop must not be retained across a later
// yield.
function* deadBeforeLaterYield() {
  let wr;
  {
    let big = {payload: new Array(1000).fill(42)};
    wr = new WeakRef(big);
    for (let i = 0; i < 3; i++) {
      yield big.payload[i];
    }
  }
  yield wr;
}
%PrepareFunctionForOptimization(deadBeforeLaterYield);
for (let k = 0; k < 3; k++) [...deadBeforeLaterYield()];
%OptimizeMaglevOnNextCall(deadBeforeLaterYield);

async function* asyncRange(n, tag) {
  let inv = {tag};
  for (let i = 0; i < n; i++) {
    yield i + ":" + inv.tag;
  }
}

async function* asyncTierGen(n) {
  let inv = {x: 1};
  for (let i = 0; i < n; i++) {
    yield i + inv.x;
  }
}

async function* asyncOsrGen(n) {
  let inv = {scale: 3};
  for (let i = 0; i < n; i++) {
    let sum = 0;
    for (let j = 0; j < 3; j++) {
      if (j === 1) {
        %OptimizeOsr();
        %WaitForBackgroundOptimization();
        %FinalizeOptimization();
      }
      sum += j;
    }
    yield sum + inv.scale + i;
  }
}

// The first await executed is not necessarily the first one in the function.
async function asyncFn(early, p) {
  let inv = {x: 1};
  if (early) inv.x += await p;
  let a = await p;
  let b = await p;
  return inv.x + a + b;
}

async function runAsyncTests() {
  %PrepareFunctionForOptimization(asyncRange);
  for (let k = 0; k < 3; k++) {
    for await (let x of asyncRange(3, "a")) {}
  }
  %OptimizeMaglevOnNextCall(asyncRange);
  let res = [];
  for await (let x of asyncRange(4, "opt")) res.push(x);
  assertEquals(["0:opt", "1:opt", "2:opt", "3:opt"], res);

  // Async generator created and first resumed in the interpreter, then resumed
  // in optimized code and deoptimized while suspended.
  %PrepareFunctionForOptimization(asyncTierGen);
  for (let k = 0; k < 3; k++) {
    for await (let x of asyncTierGen(3)) {}
  }
  {
    let g = asyncTierGen(6);
    assertEquals(1, (await g.next()).value);
    assertEquals(2, (await g.next()).value);
    %OptimizeMaglevOnNextCall(asyncTierGen);
    assertEquals(3, (await g.next()).value);
    assertTrue(isMaglevved(asyncTierGen));
    gc();
    assertEquals(4, (await g.next()).value);
    %DeoptimizeFunction(asyncTierGen);
    gc();
    assertEquals(5, (await g.next()).value);
    assertEquals(6, (await g.next()).value);
    assertEquals({value: undefined, done: true}, await g.next());
  }

  // OSR inside an async generator loop.
  %PrepareFunctionForOptimization(asyncOsrGen);
  res = [];
  for await (let x of asyncOsrGen(3)) res.push(x);
  assertEquals([6, 7, 8], res);

  // Plain async function, deoptimized while suspended.
  %PrepareFunctionForOptimization(asyncFn);
  for (let k = 0; k < 3; k++) {
    await asyncFn(k == 0, 10);
  }
  %OptimizeMaglevOnNextCall(asyncFn);
  assertEquals(21, await asyncFn(false, 10));
  assertTrue(isMaglevved(asyncFn));
  assertEquals(31, await asyncFn(true, 10));
  {
    let promise = asyncFn(false, 10);
    %DeoptimizeFunction(asyncFn);
    gc();
    assertEquals(21, await promise);
  }

  // Dead local collected while suspended at later yield.
  let gLater = deadBeforeLaterYield();
  assertEquals(42, gLater.next().value);
  assertEquals(42, gLater.next().value);
  assertEquals(42, gLater.next().value);
  let wrLater = gLater.next().value;
  await new Promise(r => setTimeout(r, 0));
  await gc({type: 'major', execution: 'async'});
  assertEquals(undefined, wrLater.deref());
  assertEquals({value: undefined, done: true}, gLater.next());
}

assertPromiseResult(runAsyncTests());

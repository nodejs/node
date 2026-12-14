// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --expose-gc
// Flags: --verify-heap

// Generator suspend and resume in Turbolev code: the generator object register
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
%OptimizeFunctionOnNextCall(rangeGen);
assertEquals([1, 2, 3, 4, 5], [...rangeGen(1, 5)]);
assertOptimized(rangeGen);
// Also exercise HeapNumber upperbound (mixed Smi/HeapNumber invariants).
let big = [];
for (let x of rangeGen(1, 5)) big.push(x);
assertEquals([1, 2, 3, 4, 5], big);
let bigIter = rangeGen(1, Number.MAX_SAFE_INTEGER);
assertEquals(1, bigIter.next().value);
assertEquals(2, bigIter.next().value);
assertEquals({value: 99, done: true}, bigIter.return(99));
assertEquals({value: undefined, done: true}, bigIter.next());

// Heap object locals survive GC across multiple yields.
function* heapInvariantGen(a, b, c) {
  let obj1 = {v: a};
  let obj2 = {v: b};
  let tag = "hello_" + c;
  for (let i = 0; i < 6; i++) {
    yield obj1.v + obj2.v + i + ":" + tag;
  }
}
%PrepareFunctionForOptimization(heapInvariantGen);
for (let k = 0; k < 3; k++) [...heapInvariantGen(1, 2, k)];
%OptimizeFunctionOnNextCall(heapInvariantGen);
{
  let g = heapInvariantGen(10, 20, "x");
  assertEquals("30:hello_x", g.next().value);
  gc();
  assertEquals("31:hello_x", g.next().value);
  gc();
  assertEquals("32:hello_x", g.next().value);
  assertEquals("33:hello_x", g.next().value);
  assertEquals("34:hello_x", g.next().value);
  assertEquals("35:hello_x", g.next().value);
  assertEquals({value: undefined, done: true}, g.next());
}

// Nested resumable loops: outer invariant, outer-variant/inner-invariant,
// and inner-only variant locals.
function* nestedGen(base) {
  let outerObj = {v: base};
  for (let i = 0; i < 3; i++) {
    let innerObj = {v: i * 10};
    yield outerObj.v + innerObj.v;
    for (let j = 0; j < 2; j++) {
      yield outerObj.v + innerObj.v + j + 1;
    }
  }
}
%PrepareFunctionForOptimization(nestedGen);
for (let k = 0; k < 3; k++) [...nestedGen(k)];
%OptimizeFunctionOnNextCall(nestedGen);
assertEquals([100, 101, 102, 110, 111, 112, 120, 121, 122], [...nestedGen(100)]);

// Multiple yields inside one loop, with Smi and read-only root locals.
function* multiYieldAndRoots(n) {
  let inv = {k: 7};
  let undef = undefined;
  let flag = true;
  for (let i = 0; i < n; i++) {
    yield i;
    yield flag ? inv.k : undef;
  }
}
%PrepareFunctionForOptimization(multiYieldAndRoots);
for (let k = 0; k < 3; k++) [...multiYieldAndRoots(3)];
%OptimizeFunctionOnNextCall(multiYieldAndRoots);
assertEquals([0, 7, 1, 7, 2, 7], [...multiYieldAndRoots(3)]);

// Mixed-tier transitions: Ignition -> Turbolev -> deopt mid-loop -> Ignition.
let shouldDeopt = false;
function maybeDeopt(x) {
  if (shouldDeopt) {
    %DeoptimizeFunction(mixedTierGen);
  }
  return x;
}
%NeverOptimizeFunction(maybeDeopt);

function* mixedTierGen(start, end) {
  let inv = {offset: 100};
  for (let i = start; i < end; i++) {
    let v = maybeDeopt(i + inv.offset);
    yield v;
  }
}
%PrepareFunctionForOptimization(mixedTierGen);
for (let k = 0; k < 3; k++) [...mixedTierGen(0, 4)];

// Create & run first yield in Ignition, then optimize mid-generator!
{
  let g = mixedTierGen(0, 5);
  assertEquals(100, g.next().value);
  %OptimizeFunctionOnNextCall(mixedTierGen);
  assertEquals(101, g.next().value);
  assertEquals(102, g.next().value);
  // Deopt mid-loop on i === 3.
  shouldDeopt = true;
  assertEquals(103, g.next().value);
  shouldDeopt = false;
  // Finish in Ignition.
  assertEquals(104, g.next().value);
  assertEquals({value: undefined, done: true}, g.next());
}

// Deopt on the final iteration of the loop, including when followed by a
// subsequent yield outside the loop.
let deoptAfterLoopFlag = false;
function maybeDeoptAfterLoop(x) {
  if (deoptAfterLoopFlag) {
    %DeoptimizeFunction(deoptFinalIterThenYield);
  }
  return x;
}
%NeverOptimizeFunction(maybeDeoptAfterLoop);

function* deoptFinalIterThenYield(n) {
  let inv = {tag: 50};
  for (let i = 0; i < n; i++) {
    yield inv.tag + i;
    maybeDeoptAfterLoop(i);
  }
  yield "after";
  return "done";
}
%PrepareFunctionForOptimization(deoptFinalIterThenYield);
for (let k = 0; k < 3; k++) {
  let g = deoptFinalIterThenYield(2);
  assertEquals(50, g.next().value);
  assertEquals(51, g.next().value);
  assertEquals("after", g.next().value);
  assertEquals({value: "done", done: true}, g.next());
}
{
  %OptimizeFunctionOnNextCall(deoptFinalIterThenYield);
  let g = deoptFinalIterThenYield(3);
  assertEquals(50, g.next().value);
  assertEquals(51, g.next().value);
  assertEquals(52, g.next().value);
  // Deopt between ResumeGenerator on the final iteration and loop exit.
  deoptAfterLoopFlag = true;
  assertEquals("after", g.next().value);
  deoptAfterLoopFlag = false;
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
%OptimizeFunctionOnNextCall(deoptWhileSuspended);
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
  %OptimizeFunctionOnNextCall(deoptWhileSuspended);
  assertEquals(3, g.next().value);
  assertEquals(4, g.next().value);
  %DeoptimizeFunction(deoptWhileSuspended);
  assertEquals(5, g.next().value);
  assertEquals(6, g.next().value);
  assertEquals({value: undefined, done: true}, g.next());
}

// Nested while loops with labeled `continue outer;` (backward JumpLoop exit
// out of inner loop to outer loop header).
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
%OptimizeFunctionOnNextCall(continueOuterGen);
assertEquals([111, 121, 131], [...continueOuterGen()]);

// Sequential resumable loops.
function* sequentialLoopsGen(a, b) {
  {
    let first = {v: a};
    for (let i = 0; i < 3; i++) yield first.v + i;
  }
  {
    let second = {v: b};
    for (let j = 0; j < 3; j++) yield second.v + j;
  }
}
%PrepareFunctionForOptimization(sequentialLoopsGen);
for (let k = 0; k < 3; k++) [...sequentialLoopsGen(1, 10)];
%OptimizeFunctionOnNextCall(sequentialLoopsGen);
assertEquals([10, 11, 12, 20, 21, 22], [...sequentialLoopsGen(10, 20)]);

{
  %OptimizeFunctionOnNextCall(mixedTierGen);
  let g = mixedTierGen(0, 3);
  assertEquals(100, g.next().value);
  assertEquals(101, g.next().value);
  shouldDeopt = true;
  assertEquals(102, g.next().value);
  shouldDeopt = false;
  assertEquals({value: undefined, done: true}, g.next());
}

// Early termination via throw() and try/catch/finally.
function* withFinally(arr) {
  let tag = {name: "inv"};
  let log = [];
  try {
    for (let i = 0; i < arr.length; i++) {
      yield arr[i] + ":" + tag.name;
    }
  } catch (e) {
    log.push("caught:" + e + ":" + tag.name);
    yield log.join(",");
  } finally {
    log.push("finally:" + tag.name);
  }
  return log.join("|");
}
%PrepareFunctionForOptimization(withFinally);
for (let k = 0; k < 3; k++) {
  [...withFinally([1, 2])];
  let g = withFinally([1, 2]);
  g.next();
  g.throw("boom");
  g.next();
}
%OptimizeFunctionOnNextCall(withFinally);
{
  let g = withFinally([1, 2, 3]);
  assertEquals("1:inv", g.next().value);
  assertEquals({value: "caught:err:inv", done: false}, g.throw("err"));
  assertEquals({value: "caught:err:inv|finally:inv", done: true}, g.next());
}
{
  let g = withFinally([1, 2, 3]);
  assertEquals("1:inv", g.next().value);
  assertEquals({value: "early", done: true}, g.return("early"));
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

// Sloppy eval, deoptimized while suspended.
function* sloppyEvalGen(n) {
  eval("var inv = {x: 1}");
  for (let i = 0; i < n; i++) {
    yield i + inv.x;
  }
}
%PrepareFunctionForOptimization(sloppyEvalGen);
for (let k = 0; k < 3; k++) [...sloppyEvalGen(3)];
%OptimizeFunctionOnNextCall(sloppyEvalGen);
{
  let g = sloppyEvalGen(5);
  assertEquals(1, g.next().value);
  assertEquals(2, g.next().value);
  assertOptimized(sloppyEvalGen);
  gc();
  assertEquals(3, g.next().value);
  %DeoptimizeFunction(sloppyEvalGen);
  gc();
  assertEquals(4, g.next().value);
  assertEquals(5, g.next().value);
  assertEquals({value: undefined, done: true}, g.next());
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
  // big is dead across this yield!
  yield wr;
}
%PrepareFunctionForOptimization(deadBeforeLaterYield);
for (let k = 0; k < 3; k++) [...deadBeforeLaterYield()];
%OptimizeFunctionOnNextCall(deadBeforeLaterYield);
{
  let g = deadBeforeLaterYield();
  assertEquals(42, g.next().value);
  assertEquals(42, g.next().value);
  assertEquals(42, g.next().value);
  // The WeakRef is only checked in runAsyncTests: within this turn its target
  // is kept alive.
  g.next();
  assertEquals({value: undefined, done: true}, g.next());
}

// Scope inspection while suspended in optimized code.
function* scopeGen(p0, p1) {
  let inv = p0 * 10 + p1;
  for (let i = 0; i < 3; i++) {
    yield inv + i;
  }
}
%PrepareFunctionForOptimization(scopeGen);
for (let k = 0; k < 3; k++) [...scopeGen(2, 3)];
%OptimizeFunctionOnNextCall(scopeGen);
{
  let g = scopeGen(4, 5);
  assertEquals(45, g.next().value);
  let blockDetails = %GetGeneratorScopeDetails(g, 0);
  let fnDetails = %GetGeneratorScopeDetails(g, 1);
  assertEquals(0, blockDetails[1].i);
  assertEquals(4, fnDetails[1].p0);
  assertEquals(5, fnDetails[1].p1);
  assertEquals(45, fnDetails[1].inv);
  assertEquals(46, g.next().value);
  blockDetails = %GetGeneratorScopeDetails(g, 0);
  fnDetails = %GetGeneratorScopeDetails(g, 1);
  assertEquals(1, blockDetails[1].i);
  assertEquals(45, fnDetails[1].inv);
  assertEquals(47, g.next().value);
  assertEquals({value: undefined, done: true}, g.next());
}

// Async generators, including nested for-await-of.
async function* asyncRange(n, tag) {
  let inv = {tag};
  for (let i = 0; i < n; i++) {
    yield i + ":" + inv.tag;
  }
}

async function* nestedAsyncGen(tree) {
  for await (let node of tree.children()) {
    if (node.children) {
      for await (let leaf of nestedAsyncGen(node)) {
        yield leaf;
      }
    } else {
      yield node.v;
    }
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
  %OptimizeFunctionOnNextCall(asyncRange);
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
    %OptimizeFunctionOnNextCall(asyncTierGen);
    assertEquals(3, (await g.next()).value);
    assertOptimized(asyncTierGen);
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
  %OptimizeFunctionOnNextCall(asyncFn);
  assertEquals(21, await asyncFn(false, 10));
  assertOptimized(asyncFn);
  assertEquals(31, await asyncFn(true, 10));
  {
    let promise = asyncFn(false, 10);
    %DeoptimizeFunction(asyncFn);
    gc();
    assertEquals(21, await promise);
  }

  // Nested async generators.
  function makeNode(items) {
    return {
      async* children() {
        for (let item of items) yield item;
      }
    };
  }
  const tree = makeNode([
    {v: 1},
    makeNode([{v: 2}, makeNode([{v: 3}, {v: 4}])]),
    {v: 5},
  ]);
  %PrepareFunctionForOptimization(nestedAsyncGen);
  for (let k = 0; k < 3; k++) {
    for await (let x of nestedAsyncGen(tree)) {}
  }
  %OptimizeFunctionOnNextCall(nestedAsyncGen);
  let leaves = [];
  for await (let x of nestedAsyncGen(tree)) leaves.push(x);
  assertEquals([1, 2, 3, 4, 5], leaves);

  // The dead local is collected while suspended at the later yield.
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

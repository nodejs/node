// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --expose-gc

// Context of generators compiled with Turbolev must survive every combination
// of interpreted and optimized suspends and resumes, whether or not the
// function pushes an inner context.

// Runs `fn(...args)` to completion twice in the interpreter and once
// optimized, checking that every run yields `expected`.
function check(fn, args, expected) {
  %PrepareFunctionForOptimization(fn);
  assertEquals(expected, [...fn(...args)]);
  assertEquals(expected, [...fn(...args)]);
  %OptimizeFunctionOnNextCall(fn);
  assertEquals(expected, [...fn(...args)]);
}

function* noContext(o) {
  yield o.v;
  gc();
  yield o.v + 1;
}
check(noContext, [{v: 1}], [1, 2]);

function* blockContext(o) {
  {
    let x = o.v;
    const f = () => x;
    yield f();
    gc();
    yield f() + 1;
  }
  yield 0;
}
check(blockContext, [{v: 1}], [1, 2, 0]);

function* catchContext(o) {
  try {
    throw o;
  } catch (e) {
    const f = () => e.v;
    yield f();
    gc();
    yield f() + 1;
  }
}
check(catchContext, [{v: 1}], [1, 2]);

function* withContext(o) {
  with (o) {
    yield v;
    yield v + 1;
  }
}
check(withContext, [{v: 1}], [1, 2]);

function* functionContext(a) {
  const f = () => a;
  yield f();
  gc();
  yield f() + 1;
}
check(functionContext, [1], [1, 2]);

// Sloppy eval always forces a function context, so these push a context too.
function* sloppyEval(a) {
  eval("var x = a");
  yield x;
  gc();
  yield x + 1;
}
check(sloppyEval, [1], [1, 2]);

function* sloppyEvalInParams(a, b = eval("var y = a; y")) {
  yield b;
  gc();
  yield b + 1;
}
check(sloppyEvalInParams, [1], [1, 2]);

// Loops with a suspend point. Without an inner context, the loop header has no
// Phi for the context, and variables of the enclosing function are loaded from
// the context that the function was entered with.
let outer = 10;
function* loopNoContext(n) {
  for (let i = 0; i < n; i++) {
    yield outer + i;
    gc();
  }
  yield outer;
}
check(loopNoContext, [3], [10, 11, 12, 10]);

// The enclosing variable changes while the generator is suspended.
function loopSeesWrites(fn) {
  outer = 10;
  const result = [];
  for (const v of fn(3)) {
    result.push(v);
    outer += 100;
  }
  outer = 10;
  return result;
}
%PrepareFunctionForOptimization(loopNoContext);
assertEquals([10, 111, 212, 310], loopSeesWrites(loopNoContext));
%OptimizeFunctionOnNextCall(loopNoContext);
assertEquals([10, 111, 212, 310], loopSeesWrites(loopNoContext));

function* nestedLoops(n) {
  for (let i = 0; i < n; i++) {
    for (let j = 0; j < n; j++) {
      yield outer + i * n + j;
    }
    yield -outer;
  }
}
check(nestedLoops, [2], [10, 11, -10, 12, 13, -10]);

// The loop is entered by falling into it and left by a break after a yield.
function* loopWithBreak(n) {
  let i = 0;
  while (true) {
    const v = yield outer + i;
    if (++i == n) break;
  }
  return outer;
}
check(loopWithBreak, [3], [10, 11, 12]);

// The loop body captures its variable, so each iteration pushes a context.
function* loopBlockContext(n) {
  for (let i = 0; i < n; i++) {
    const f = () => outer + i;
    yield f();
    gc();
    yield f() + 1;
  }
}
check(loopBlockContext, [2], [10, 11, 11, 12]);

function* loopCatchContext(n) {
  for (let i = 0; i < n; i++) {
    try {
      throw i;
    } catch (e) {
      yield outer + e;
    }
  }
}
check(loopCatchContext, [3], [10, 11, 12]);

// A handler without a binding pushes no context, but restores the context from
// a register that is reloaded on resume.
function* loopCatchNoBinding(n) {
  for (let i = 0; i < n; i++) {
    try {
      yield outer + i;
      throw 1;
    } catch {
    }
  }
}
check(loopCatchNoBinding, [3], [10, 11, 12]);

function* loopFinally(n) {
  for (let i = 0; i < n; i++) {
    try {
      yield outer + i;
      throw 1;
    } finally {
      continue;
    }
  }
}
check(loopFinally, [3], [10, 11, 12]);

function* catchBeforeLoop(n) {
  try {
    yield outer;
    throw 1;
  } catch {
  }
  for (let i = 0; i < n; i++) {
    if (i == 0) yield outer + i;
  }
}
check(catchBeforeLoop, [3], [10, 10]);

// The handler is reached by throws both before and after a resume.
function* loopThrowAroundYield(n) {
  for (let i = 0; i < n; i++) {
    try {
      if (i == 0) throw 0;
      yield outer + i;
      throw i;
    } catch {
    }
  }
}
check(loopThrowAroundYield, [3], [11, 12]);

// An async function is resumable too.
async function asyncLoop(n) {
  let sum = 0;
  for (let i = 0; i < n; i++) {
    sum += await (outer + i);
  }
  return sum;
}
function checkAsync(fn, arg, expected) {
  let result;
  fn(arg).then(v => result = v);
  %PerformMicrotaskCheckpoint();
  assertEquals(expected, result);
}
%PrepareFunctionForOptimization(asyncLoop);
checkAsync(asyncLoop, 3, 33);
checkAsync(asyncLoop, 3, 33);
%OptimizeFunctionOnNextCall(asyncLoop);
checkAsync(asyncLoop, 3, 33);

// The await is inside a catch context. An async function has no initial
// resume, so the loop is entered with the context that the function was
// entered with.
async function asyncLoopCatch(n) {
  let sum = 0;
  for (let i = 0; i < n; i++) {
    try {
      throw i;
    } catch (e) {
      sum += await (outer + e);
    }
  }
  return sum;
}
%PrepareFunctionForOptimization(asyncLoopCatch);
checkAsync(asyncLoopCatch, 3, 33);
checkAsync(asyncLoopCatch, 3, 33);
%OptimizeFunctionOnNextCall(asyncLoopCatch);
checkAsync(asyncLoopCatch, 3, 33);

// Without a Phi for the context, the load of a variable that was never
// written is a constant, and the first write deoptimizes.
let constant = 10;
function* loopConstant(n) {
  for (let i = 0; i < n; i++) {
    yield constant + i;
  }
}
check(loopConstant, [2], [10, 11]);
assertOptimized(loopConstant);
constant = 20;
assertUnoptimized(loopConstant);
assertEquals([20, 21], [...loopConstant(2)]);

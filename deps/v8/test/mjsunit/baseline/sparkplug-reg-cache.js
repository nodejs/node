// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --sparkplug --no-always-sparkplug
// Flags: --sparkplug-reg-cache --expose-gc

// Runs `f` once to get bytecode, compiles it with Sparkplug, then checks
// `f(...args) === expected(...args)` for every argument list.
function check(f, expected, argLists) {
  try { f(...argLists[0]); } catch (e) {}
  %CompileBaseline(f);
  assertTrue(isBaseline(f));
  for (const args of argLists) {
    assertEquals(expected(...args), f(...args), `${f.name}(${args})`);
  }
}

const small = [[0], [1], [2], [3], [4], [7], [-5]];

// Hits: a stored register read back several times.
function hits(a) {
  let x = a + 1;
  let y = x;
  let z = x;
  return y + z + x;
}
check(hits, a => 3 * (a + 1), small);

// Overwrites: the cached copy must follow every store.
function overwrites(a) {
  let x = a;
  x = a * 2;
  let y = x;
  x = a * 3;
  let z = x;
  return y * 10 + z;
}
check(overwrites, a => 23 * a, small);

// Remaps: several registers take turns in the pool.
function remaps(a, b, c) {
  let x = a + 1;
  let p = x;
  let y = b + 1;
  let q = y;
  let z = c + 1;
  let r = z;
  return p * 100 + q * 10 + r + x + y + z;
}
check(remaps, (a, b, c) => (a + 1) * 101 + (b + 1) * 11 + (c + 1) * 2,
      [[0, 0, 0], [1, 2, 3], [4, 5, 6], [-1, -2, -3]]);

// ForInStep increments the index slot in place.
function forIn(o) {
  let n = 0;
  let last = "";
  for (const k in o) {
    let key = k;
    n = n + 1;
    last = key;
  }
  let count = n;
  return count + ":" + last;
}
check(forIn, o => Object.keys(o).length + ":" + Object.keys(o).pop(),
      [[{a: 1}], [{a: 1, b: 2, c: 3}], [{x: 0, y: 0, z: 0, w: 0}]]);

// LdaContextSlot / LdaCurrentContextSlot through a ContextCell (mutable
// number), which calls LoadFromContextCell.
function makeContextCells() {
  let v = 0.5;
  return function outer() {
    let w = 1.25;
    return function contextCells(a) {
      v = v + w;
      let x = v;
      let y = x + a;
      w = w + 0.25;
      let z = w;
      return x + y + z + v;
    };
  };
}
{
  // Reference values from an identical closure that stays in Ignition.
  const ref = makeContextCells()();
  %NeverOptimizeFunction(ref);
  const f = makeContextCells()();
  try { makeContextCells()()(0); } catch (e) {}
  %CompileBaseline(f);
  assertTrue(isBaseline(f));
  for (const a of [0, 1, 2.5, -3, 10]) {
    assertEquals(ref(a), f(a), `contextCells(${a})`);
  }
}

// Block contexts: PushContext / PopContext keep the context in a register.
function blockContexts(n) {
  let total = 0;
  for (let i = 0; i < n; i++) {
    let v = i + 0.5;
    let get = () => v;
    v = v + 1;
    total = total + get() + v;
  }
  return total;
}
check(blockContexts, n => n * n + 2 * n, [[0], [1], [3], [10]]);

// Jumps: values must not flow across a merge.
function jumps(a) {
  let x = a * 2;
  let y;
  if (a > 3) {
    y = x + 1;
  } else {
    y = x - 1;
  }
  let z = y;
  return z + x;
}
check(jumps, a => (a > 3 ? 4 * a + 1 : 4 * a - 1), small);

// Loops: the loop header is a backward jump target.
function loop(n) {
  let s = 0;
  for (let i = 0; i < n; i++) {
    let t = i;
    s = s + t;
  }
  let r = s;
  return r + s;
}
check(loop, n => (n > 0 ? n * (n - 1) : 0), [[0], [1], [5], [20]]);

// Switches compiled to a compare chain.
function switches(a) {
  let x = a + 1;
  let r;
  switch (a) {
    case 0: r = x; break;
    case 1: r = x * 2; break;
    case 2: r = x * 3; break;
    case 3: r = x * 4; break;
    default: r = -x;
  }
  let s = r;
  return s + x;
}
check(switches, a => (a >= 0 && a <= 3 ? (a + 2) * (a + 1) : 0), small);

// Enough dense cases for a SwitchOnSmiNoFeedback jump table.
function tableSwitch(a) {
  let x = a + 1;
  let r;
  switch (a) {
    case 0: r = x; break;
    case 1: r = x * 2; break;
    case 2: r = x * 3; break;
    case 3: r = x * 4; break;
    case 4: r = x * 5; break;
    case 5: r = x * 6; break;
    case 6: r = x * 7; break;
    case 7: r = x * 8; break;
    default: r = -x;
  }
  let s = r;
  return s + x;
}
check(tableSwitch, a => (a >= 0 && a <= 7 ? (a + 2) * (a + 1) : 0),
      [[0], [1], [3], [6], [7], [8], [-1]]);

// Exception handlers: the catch block is entered from the middle of the try.
function handlers(a) {
  let x = a + 1;
  let y = x;
  try {
    if (a & 1) throw y;
    y = x * 2;
  } catch (e) {
    let z = e;
    return z + x + 100;
  } finally {
    x = x + 0;
  }
  return y + x;
}
check(handlers, a => (a & 1 ? 2 * a + 102 : 3 * a + 3), small);

// Generators: registers are saved and restored around each yield.
function* gen(a) {
  let x = a + 1;
  let y = x;
  let got = yield y;
  let z = got;
  yield z + x;
  let w = x;
  return w + y;
}
{
  gen(0).next();
  %CompileBaseline(gen);
  for (const a of [0, 1, 5, -2]) {
    const g = gen(a);
    assertEquals(a + 1, g.next().value);
    assertEquals(10 + a + 1, g.next(10).value);
    assertEquals(2 * (a + 1), g.next().value);
    assertTrue(g.next().done);
  }
}

// OSR out of Sparkplug while values are cached.
function osr(n) {
  let acc = 0;
  let k = n;
  for (let i = 0; i < n; i++) {
    let t = k;
    acc = acc + t + i;
    if (i == 5) %OptimizeOsr();
  }
  let r = acc;
  return r;
}
%PrepareFunctionForOptimization(osr);
check(osr, n => n * n + (n * (n - 1)) / 2, [[0], [3], [10], [30]]);

// GC: objects move under a call; the stack slots are updated, the cache must
// not be used afterwards.
function gcMove(a, minor) {
  let o = {v: a};
  let p = o;
  gc(minor ? {type: 'minor'} : undefined);
  let q = p;
  let s = q.v + o.v;
  let o2 = {v: s};
  let p2 = o2;
  gc();
  return p2.v + p.v;
}
check(gcMove, a => 3 * a, [[1, true], [2, false], [3, true], [4, false]]);

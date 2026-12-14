// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc --stack-size=100

// Tests ResumeGeneratorTrampoline fast paths (0, 1, 2, 3 formal parameters),
// general loop path (4, 5, 16, 200 parameters), rest/default parameters,
// receiver (`this`) preservation, non-undefined sent values under GC, and
// stack overflow handling across parameter counts. The sync checks run
// unoptimized, on Maglev, and on Turbofan.

const receiver = {tag: "recv"};

function* gen0() {
  let x = yield this.tag + ":0";
  return this.tag + ":" + x;
}

function* gen1(a) {
  let x = yield [this.tag, a];
  return [this.tag, a, x];
}

function* gen2(a, b) {
  let x = yield [this.tag, a, b];
  return [this.tag, a, b, x];
}

function* gen3(a, b, c) {
  let x = yield [this.tag, a, b, c];
  return [this.tag, a, b, c, x];
}

function* gen4(a, b, c, d) {
  let x = yield [this.tag, a, b, c, d];
  return [this.tag, a, b, c, d, x];
}

function* gen5(a, b, c, d, e) {
  let x = yield [this.tag, a, b, c, d, e];
  return [this.tag, a, b, c, d, e, x];
}

function* genRest(...args) {
  let x = yield [this.tag, ...args];
  return [this.tag, ...args, x];
}

function* genDefault(a = 10, b = 20, c = 30) {
  let x = yield [this.tag, a, b, c];
  return [this.tag, a, b, c, x];
}

function* gen16(p0, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12, p13,
                p14, p15) {
  let sum = p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7 + p8 + p9 + p10 + p11 +
            p12 + p13 + p14 + p15;
  let x = yield [this.tag, sum, p0, p15];
  return [this.tag, sum, p0, p15, x];
}

const paramNames = Array.from({length: 200}, (_, i) => "p" + i);
const gen200 = eval(
    `(function*(${paramNames.join(",")}) { ` +
    `let x = yield [this.tag, p0, p99, p199]; ` +
    `return [this.tag, p0, p99, p199, x]; })`);
const args200 = Array.from({length: 200}, (_, i) => i * 2);

function runSyncChecks() {
  {
    let g = gen0.call(receiver);
    assertEquals({value: "recv:0", done: false}, g.next());
    let sent = {v: "s0"};
    gc();
    assertEquals({value: "recv:[object Object]", done: true}, g.next(sent));
  }
  {
    let g = gen1.call(receiver, "p0");
    assertEquals(["recv", "p0"], g.next().value);
    assertEquals(["recv", "p0", "s1"], g.next("s1").value);
  }
  {
    let g = gen2.call(receiver, "p0", "p1");
    assertEquals(["recv", "p0", "p1"], g.next().value);
    assertEquals(["recv", "p0", "p1", "s2"], g.next("s2").value);
  }
  {
    let g = gen3.call(receiver, "p0", "p1", "p2");
    assertEquals(["recv", "p0", "p1", "p2"], g.next().value);
    assertEquals(["recv", "p0", "p1", "p2", "s3"], g.next("s3").value);
  }
  {
    let g = gen4.call(receiver, "p0", "p1", "p2", "p3");
    assertEquals(["recv", "p0", "p1", "p2", "p3"], g.next().value);
    assertEquals(["recv", "p0", "p1", "p2", "p3", "s4"], g.next("s4").value);
  }
  {
    let g = gen5.call(receiver, "p0", "p1", "p2", "p3", "p4");
    assertEquals(["recv", "p0", "p1", "p2", "p3", "p4"], g.next().value);
    assertEquals(["recv", "p0", "p1", "p2", "p3", "p4", "s5"],
                 g.next("s5").value);
  }
  {
    let g = genRest.call(receiver, 1, 2, 3, 4);
    assertEquals(["recv", 1, 2, 3, 4], g.next().value);
    assertEquals(["recv", 1, 2, 3, 4, 99], g.next(99).value);
  }
  {
    let g = genDefault.call(receiver, 1);
    assertEquals(["recv", 1, 20, 30], g.next().value);
    assertEquals(["recv", 1, 20, 30, 40], g.next(40).value);
  }
  {
    let g = gen16.call(receiver, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
                       14, 15);
    assertEquals(["recv", 120, 0, 15], g.next().value);
    assertEquals(["recv", 120, 0, 15, "ok"], g.next("ok").value);
  }

  {
    let g = gen200.apply(receiver, args200);
    assertEquals(["recv", 0, 198, 398], g.next().value);
    assertEquals(["recv", 0, 198, 398, "end"], g.next("end").value);
  }

  // Non-undefined HeapObject input values with GC between yields.
  function* echo3(a, b, c) {
    let v = {a, b, c};
    for (let i = 0; i < 10; i++) {
      let inp = yield v;
      v = {prev: v.a ?? i, inp};
    }
    return v;
  }
  let ge = echo3("x", "y", "z");
  let cur = ge.next().value;
  assertEquals("x", cur.a);
  for (let i = 0; i < 10; i++) {
    let payload = {iter: i, arr: [i, i + 1]};
    if (i % 3 === 0) gc();
    cur = ge.next(payload).value;
    assertEquals(i, cur.inp.iter);
  }
}

const syncGenerators = [
  gen0, gen1, gen2, gen3, gen4, gen5, genRest, genDefault, gen16, gen200
];
for (const f of syncGenerators) %PrepareFunctionForOptimization(f);
runSyncChecks();
runSyncChecks();
for (const f of syncGenerators) %OptimizeMaglevOnNextCall(f);
runSyncChecks();
for (const f of syncGenerators) %OptimizeFunctionOnNextCall(f);
runSyncChecks();

// Stack overflow checks for 0-param, 3-param (unrolled fast paths), and
// 200-param (loop path) generators.
function* rec0() {
  yield 1;
  let g = rec0();
  g.next();
  g.next();
}
assertThrows(() => {
  let g = rec0();
  g.next();
  g.next();
}, RangeError);

function* rec3(a, b, c) {
  yield a + b + c;
  let g = rec3(a + 1, b + 1, c + 1);
  g.next();
  g.next();
}
assertThrows(() => {
  let g = rec3(1, 2, 3);
  g.next();
  g.next();
}, RangeError);

const manyParams = Array.from({length: 200}, (_, i) => "p" + i).join(",");
const recMany = eval(
    `(function* recMany(${manyParams}) { ` +
    `yield p0 + p199; ` +
    `let g = recMany(${manyParams}); g.next(); g.next(); })`);
assertThrows(() => {
  let g = recMany(...Array.from({length: 200}, (_, i) => i));
  g.next();
  g.next();
}, RangeError);

// Async generators across 0, 1, 2, 3, 5 formal parameters.
async function* agen0() { return yield [this.tag, 0]; }
async function* agen1(a) { return yield [this.tag, a]; }
async function* agen2(a, b) { return yield [this.tag, a, b]; }
async function* agen3(a, b, c) { return yield [this.tag, a, b, c]; }
async function* agen5(a, b, c, d, e) { return yield [this.tag, a, b, c, d, e]; }

async function checkAsync(g, expected) {
  assertEquals({value: expected, done: false}, await g.next());
  assertEquals({value: "sent", done: true}, await g.next("sent"));
}

async function runAsyncChecks() {
  for (let i = 0; i < 20; i++) {
    await checkAsync(agen0.call(receiver), ["recv", 0]);
    await checkAsync(agen1.call(receiver, 1), ["recv", 1]);
    await checkAsync(agen2.call(receiver, 1, 2), ["recv", 1, 2]);
    await checkAsync(agen3.call(receiver, 1, 2, 3), ["recv", 1, 2, 3]);
    await checkAsync(agen5.call(receiver, 1, 2, 3, 4, 5),
                     ["recv", 1, 2, 3, 4, 5]);
  }
}

assertPromiseResult(runAsyncChecks());

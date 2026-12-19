// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// Exercise lazy constant emission and per-edge Phi constant emission in
// TurbolevGraphBuilder across switch-in-loop Phis, loop backedge Phis,
// TurnLoopIntoMerge, multi-predecessor untagged exception Phis, OSR,
// eager/lazy deopt frame states, nested generator loops, inlined returns, and
// shared constants across multiple Phis.

function switchPhiConstants(arr, obj) {
  let acc = 0;
  for (let i = 0; i < arr.length; i++) {
    let s = "default";
    let d = 0.25;
    switch (arr[i]) {
      case 0:
        s = "zero";
        d = 1.5;
        obj.tag = "k0";
        break;
      case 1:
        s = "one";
        d = 2.5;
        obj.tag = "k1";
        break;
      case 2:
        s = "two";
        d = 3.5;
        obj.tag = "k2";
        break;
      default:
        s = "other";
        d = 4.5;
        obj.tag = "kd";
        break;
    }
    obj.last = s;
    acc += s.length + d;
  }
  return acc;
}

const arr = [0, 1, 2, 3, 0, 2];
const obj = { last: "", tag: "" };
%PrepareFunctionForOptimization(switchPhiConstants);
assertEquals(39, switchPhiConstants(arr, obj));
assertEquals("two", obj.last);
assertEquals("k2", obj.tag);
%OptimizeFunctionOnNextCall(switchPhiConstants);
assertEquals(39, switchPhiConstants(arr, obj));
assertEquals("two", obj.last);
assertEquals("k2", obj.tag);
assertOptimized(switchPhiConstants);

function loopBackedgeConstantPhi(n, reset) {
  let x = 10;
  let total = 0;
  for (let i = 0; i < n; i++) {
    total += x;
    x = reset ? 1 : 2;
  }
  return total + x;
}

%PrepareFunctionForOptimization(loopBackedgeConstantPhi);
assertEquals(18, loopBackedgeConstantPhi(4, false));
assertEquals(14, loopBackedgeConstantPhi(4, true));
%OptimizeFunctionOnNextCall(loopBackedgeConstantPhi);
assertEquals(18, loopBackedgeConstantPhi(4, false));
assertEquals(14, loopBackedgeConstantPhi(4, true));
assertOptimized(loopBackedgeConstantPhi);

// Loop whose backedge is unreachable (TurnLoopIntoMerge) with constant Phis.
function deadBackedgeLoop(a) {
  let x = "c0";
  let y = 1.5;
  let z = 7;
  for (let i = 0; i < 10; i++) {
    if (a) {
      x = "c1";
      y = 2.5;
      z = 8;
    }
    return x + y + z + i;
  }
  return x;
}

%PrepareFunctionForOptimization(deadBackedgeLoop);
assertEquals("c12.580", deadBackedgeLoop(true));
assertEquals("c01.570", deadBackedgeLoop(false));
%OptimizeFunctionOnNextCall(deadBackedgeLoop);
assertEquals("c12.580", deadBackedgeLoop(true));
assertEquals("c01.570", deadBackedgeLoop(false));
assertOptimized(deadBackedgeLoop);

// Multi-predecessor catch with untagged (Int32, Float64) and tagged constant
// exception Phis (exercises TagExceptionPhiInputsForBlock / InsertTaggingForPhis).
function maybeThrow(x) {
  if (x) throw new Error("boom" + x);
  return x;
}
%NeverOptimizeFunction(maybeThrow);

function exceptionPhiConstants(a, b) {
  let i32 = 1;
  let f64 = 0.5;
  let str = "s0";
  let big = 0x7fffffff;
  let r = "";
  try {
    maybeThrow(a === 1);
    i32 = 2;
    f64 = 1.5;
    str = "s1";
    big = -0x80000000;
    maybeThrow(a === 2 ? 2 : 0);
    i32 = 3;
    f64 = 2.5;
    str = "s2";
    big = 12345678;
    maybeThrow(a === 3 ? 3 : 0);
    i32 = 4;
    f64 = NaN;
    str = "s3";
    big = 0;
  } catch (e) {
    for (let i = 0; i < b; i++) {
      r += i32 + ":" + f64 + ":" + str + ":" + big + ";";
    }
  }
  return r + "|" + i32 + f64 + str + big;
}

%PrepareFunctionForOptimization(exceptionPhiConstants);
assertEquals("|4NaNs30", exceptionPhiConstants(0, 1));
assertEquals("1:0.5:s0:2147483647;|10.5s02147483647", exceptionPhiConstants(1, 1));
assertEquals("2:1.5:s1:-2147483648;|21.5s1-2147483648", exceptionPhiConstants(2, 1));
assertEquals("3:2.5:s2:12345678;|32.5s212345678", exceptionPhiConstants(3, 1));
%OptimizeFunctionOnNextCall(exceptionPhiConstants);
assertEquals("|4NaNs30", exceptionPhiConstants(0, 2));
assertEquals(
    "1:0.5:s0:2147483647;1:0.5:s0:2147483647;|10.5s02147483647",
    exceptionPhiConstants(1, 2));
assertEquals("2:1.5:s1:-2147483648;|21.5s1-2147483648", exceptionPhiConstants(2, 1));
assertEquals("3:2.5:s2:12345678;|32.5s212345678", exceptionPhiConstants(3, 1));
assertOptimized(exceptionPhiConstants);

// Nested generator loops with yields, constant Phis, and try/catch.
function* nestedGeneratorLoop(n, m) {
  let a = "A";
  let b = 0.5;
  let c = 1;
  for (let i = 0; i < n; i++) {
    for (let j = 0; j < m; j++) {
      try {
        const got = yield a + b + c;
        if (got === "throw") throw 1;
        a = j & 1 ? "B" : "C";
        b = j & 1 ? 1.5 : 2.5;
        c = j & 1 ? 2 : 3;
      } catch (e) {
        a = "E";
        b = -1.5;
        c = -1;
      }
    }
    yield "outer" + a;
    a = "A";
    b = 0.5;
    c = 1;
  }
  return a + b + c;
}

function driveGen() {
  const out = [];
  const g = nestedGeneratorLoop(2, 3);
  let r = g.next();
  let step = 0;
  while (!r.done) {
    out.push(r.value);
    r = g.next(++step === 4 ? "throw" : undefined);
  }
  out.push(r.value);
  return out.join(",");
}

%PrepareFunctionForOptimization(nestedGeneratorLoop);
const genExpected = driveGen();
driveGen();
%OptimizeFunctionOnNextCall(nestedGeneratorLoop);
assertEquals(genExpected, driveGen());
assertOptimized(nestedGeneratorLoop);

// Multiple Phis sharing the same constant on one edge, plus inlined return
// merge with distinct constant types.
function pickConstant(x) {
  if (x === 0) return "zero";
  if (x === 1) return 1.5;
  if (x === 2) return 42;
  if (x === 3) return null;
  if (x === 4) return undefined;
  return true;
}

function sharedAndInlined(a, x) {
  let u, v, w;
  if (a) {
    u = "same";
    v = "same";
    w = "same";
  } else {
    u = "same";
    v = "other";
    w = "same";
  }
  return u + v + w + ":" + pickConstant(x);
}

%PrepareFunctionForOptimization(pickConstant);
%PrepareFunctionForOptimization(sharedAndInlined);
for (let i = 0; i <= 5; i++) {
  sharedAndInlined(true, i);
  sharedAndInlined(false, i);
}
%OptimizeFunctionOnNextCall(sharedAndInlined);
assertEquals("samesamesame:zero", sharedAndInlined(true, 0));
assertEquals("sameothersame:1.5", sharedAndInlined(false, 1));
assertEquals("samesamesame:42", sharedAndInlined(true, 2));
assertEquals("sameothersame:null", sharedAndInlined(false, 3));
assertEquals("samesamesame:undefined", sharedAndInlined(true, 4));
assertEquals("sameothersame:true", sharedAndInlined(false, 5));
assertOptimized(sharedAndInlined);

// Eager and lazy deopt frame states materializing lazy constants.
let triggerLazyDeopt = false;
function maybeLazyDeopt() {
  if (triggerLazyDeopt) %DeoptimizeFunction(deoptWithLazyConstants);
}
%NeverOptimizeFunction(maybeLazyDeopt);

function deoptWithLazyConstants(o, c) {
  let s = c ? "t" : "f";
  let d = c ? 0.125 : 0.25;
  let n = c ? 5 : 6;
  let v = o.x;
  maybeLazyDeopt();
  return s + d + n + v;
}

%PrepareFunctionForOptimization(deoptWithLazyConstants);
assertEquals("t0.12551", deoptWithLazyConstants({ x: 1 }, true));
assertEquals("f0.2562", deoptWithLazyConstants({ x: 2 }, false));
%OptimizeFunctionOnNextCall(deoptWithLazyConstants);
assertEquals("t0.12551", deoptWithLazyConstants({ x: 1 }, true));
assertOptimized(deoptWithLazyConstants);
// Lazy deopt:
triggerLazyDeopt = true;
assertEquals("f0.2562", deoptWithLazyConstants({ x: 2 }, false));
// Eager deopt on map change:
triggerLazyDeopt = false;
%PrepareFunctionForOptimization(deoptWithLazyConstants);
assertEquals("t0.12551", deoptWithLazyConstants({ x: 1 }, true));
%OptimizeFunctionOnNextCall(deoptWithLazyConstants);
assertEquals("t0.1255undefined", deoptWithLazyConstants({ y: 0 }, true));

// OSR with constant Phis.
function osrConstantPhis(n) {
  let s = "init";
  let d = 0.5;
  let acc = 0;
  for (let i = 0; i < n; i++) {
    if (i === 5) %OptimizeOsr();
    acc += s.length + d;
    if (i & 1) {
      s = "odd";
      d = 1.5;
    } else {
      s = "evens";
      d = 2.5;
    }
  }
  return acc + s;
}

%PrepareFunctionForOptimization(osrConstantPhis);
assertEquals("16.5evens", osrConstantPhis(3));
assertEquals("12000odd", osrConstantPhis(2000));

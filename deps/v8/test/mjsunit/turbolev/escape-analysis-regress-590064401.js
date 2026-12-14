// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis

function nop() {}
%NeverOptimizeFunction(nop);

function Empty() {}
function Box() {
  this.ref = 1;
}

function helper(cur, box, val, skip) {
  if (skip) return 0;
  cur.ref = val;
  let node = box.ref;
  if (node) {
    if (node) {
      box.ref = 1;
      return 3;
    }
  }
  box.ref = 1;
}

%PrepareFunctionForOptimization(Box);
%PrepareFunctionForOptimization(helper);

let b = new Box();
helper(b, b, 0, false);
helper(new Empty(), new Box(), {}, false);

const dummy = {};

function foo(skip, cond) {
  new Empty();
  let o = { a: 1 };
  let box = new Box();
  if (cond) {}
  let holder = { b: dummy };
  holder.b = box;
  nop();
  let cur = holder.b;
  return helper(cur, box, o, skip);
}

%PrepareFunctionForOptimization(foo);
assertEquals(0, foo(true, true));
assertEquals(0, foo(true, false));

%OptimizeFunctionOnNextCall(foo);
assertEquals(0, foo(true, true));
assertEquals(3, foo(false, true));

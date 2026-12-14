// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --hole-fuzzing

// CHECK: Caught harmless memory access violation (Hole trap)

class A {
  constructor() {
    this.a = 1;
    this.b = 2;
    this.c = 3;
    this.d = 4;
  }
}

function makeA() {
  const a = new A();
  a.d = 10;
  return a;
}

for (let i = 0; i < 10; i++) {
  makeA();
}

function Holder(a) {
  this.x = a;
}

for (let i = 0; i < 10; i++) {
  new Holder(makeA());
}

const o1 = new Holder(makeA());
const o2 = new Holder(makeA());

function foo(o) {
  o.x.d = 42;
}

%PrepareFunctionForOptimization(foo);
foo(o1);
foo(o2);
%OptimizeMaglevOnNextCall(foo);
foo(o1);

const uninitialized_hole = %LeakHole(7);
Object.defineProperty(o1, 'x', { value: uninitialized_hole });

foo(o1);

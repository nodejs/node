// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

class Derived extends Number {}

let active = true;

function foo(mode) {
  if (!active) return;
  let c = undefined;
  let d = -1;
  if (mode) {
    c = Derived;
    d = 1;
  }
  for (let i = 0; i < 1; i++) {
    for (let k = 0; k < 1; k++) {}
    new c();
    new c();
    0 / d;
    c = Derived;
  }
}

function main() {
  return foo();
}

%PrepareFunctionForOptimization(Derived);
%PrepareFunctionForOptimization(foo);
%PrepareFunctionForOptimization(main);

foo(true);
active = false;
main();

%OptimizeFunctionOnNextCall(main);
main();

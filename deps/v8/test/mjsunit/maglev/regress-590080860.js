// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Make the JSArrayIterator map unstable so its known map is cleared across
// side effects while its inlined fields remain known.
const tmp = [1].values();
tmp.extra = 1;

function trap1() { return 1; }
function trap2() { return 2; }

const arr = [1];
arr.get = trap2;
arr.get = trap1;

const p = new Proxy({a: 1}, arr);

function bar(obj, cond) {
  if (cond) return obj.a;
  return 0;
}

function effect() {}
%NeverOptimizeFunction(effect);

function foo(a, cond) {
  const it = a.values();
  effect();
  let s = a.get === trap1 ? 1 : 0;
  for (let i = 0; i < 3; i++) {
    s += bar(it, cond);
  }
  return s;
}

%PrepareFunctionForOptimization(trap1);
%PrepareFunctionForOptimization(bar);
%PrepareFunctionForOptimization(foo);

bar(p, true);
bar(p, false);
foo(arr, false);
foo(arr, false);

%OptimizeFunctionOnNextCall(foo);
assertEquals(1, foo(arr, false));

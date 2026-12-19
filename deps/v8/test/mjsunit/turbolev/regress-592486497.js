// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --trace-turbo

function getAt() {
  for (let i = 0; i < 5; i++) {}
  return Array.prototype.at;
}

function foo(a) {
  a[0];
  return getAt().call(a);
}

%PrepareFunctionForOptimization(getAt);
%PrepareFunctionForOptimization(foo);
assertEquals(42, foo([42]));
assertEquals(undefined, foo([]));

%OptimizeFunctionOnNextCall(foo);
assertEquals(42, foo([42]));
assertEquals(undefined, foo([]));

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --for-of-optimization

const proto = {
  next() {
    const x = this.x;
    const done = !x;
    // After this load x is known to be an object, so `done` is known to be
    // false when the loop branches on it.
    x.a;
    return {done, value: 42};
  },
};

const iter1 = {__proto__: proto, x: 1};
iter1.x = {a: 1};
const iter2 = {__proto__: proto, x: {a: 2}};
let toggle = false;

const iterable = {
  [Symbol.iterator]() {
    toggle = !toggle;
    return toggle ? iter1 : iter2;
  },
};

function first(it) {
  for (const v of it) {
    return v;
  }
  return 0;
}

%PrepareFunctionForOptimization(first);
%PrepareFunctionForOptimization(proto.next);
assertEquals(42, first(iterable));
assertEquals(42, first(iterable));
%OptimizeMaglevOnNextCall(first);
assertEquals(42, first(iterable));

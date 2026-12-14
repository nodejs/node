// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan
// Flags: --no-optimize-on-next-call-optimizes-to-maglev

// Iterating over an inlined-allocated array whose map transitioned (here, the
// result of an inlined Array.prototype.map transitioning from
// HOLEY_SMI_ELEMENTS to HOLEY_ELEMENTS) must use MapInference rather than the
// allocation's creation-time VirtualObject::map(), avoiding a wrong-map deopt
// loop in TryReduceArrayIteratorPrototypeNext.

class Base {
  constructor(params) {
    let sum = 0;
    for (let p of params) {
      sum += p.x;
    }
    this.sum = sum;
  }
}

class Sub extends Base {
  constructor(params) {
    super(params);
  }
}

function makeObj(x) {
  return {x};
}

function foo(arr) {
  let mapped = arr.map(makeObj);
  return new Sub(mapped).sum;
}

%PrepareFunctionForOptimization(Base);
%PrepareFunctionForOptimization(Sub);
%PrepareFunctionForOptimization(makeObj);
%PrepareFunctionForOptimization(foo);

for (let i = 0; i < 50; i++) {
  assertEquals(1, new Base([{x: 1}]).sum);
}
for (let i = 0; i < 5; i++) {
  assertEquals(3, foo([1, 2]));
}

// First optimization may learn HOLEY_ELEMENTS at GetIterator; subsequent
// optimizations must stay optimized without a wrong-map deopt loop.
%OptimizeFunctionOnNextCall(foo);
assertEquals(3, foo([1, 2]));
new Base([{x: 1}]);

for (let i = 0; i < 3; i++) {
  %OptimizeFunctionOnNextCall(foo);
  assertEquals(3, foo([1, 2]));
  assertOptimized(foo);
  new Base([{x: 1}]);
}

// Polymorphic PACKED_SMI_ELEMENTS / PACKED_DOUBLE_ELEMENTS transition on an
// inlined-allocated array literal exercises the double/tagged split path.
function maybeDouble(a, doIt) {
  if (doIt) a[0] = 1.5;
}
%NeverOptimizeFunction(maybeDouble);

function iterSum(a) {
  let sum = 0;
  for (let x of a) {
    sum += x;
  }
  return sum;
}

function polySmiDouble(cond) {
  let a = [1, 2];
  maybeDouble(a, cond);
  return iterSum(a);
}

%PrepareFunctionForOptimization(iterSum);
%PrepareFunctionForOptimization(polySmiDouble);
assertEquals(3, iterSum([1, 2]));
assertEquals(3.5, iterSum([1.5, 2]));
assertEquals(3, polySmiDouble(false));
assertEquals(3, polySmiDouble(false));
%OptimizeFunctionOnNextCall(polySmiDouble);
assertEquals(3, polySmiDouble(false));
assertEquals(3.5, polySmiDouble(true));
assertOptimized(polySmiDouble);

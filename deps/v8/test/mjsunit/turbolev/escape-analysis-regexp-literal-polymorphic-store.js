// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc --verify-heap
// Flags: --turbolev --turbolev-escape-analysis --turbofan

// A polymorphic store with a dead arm that writes a tagged value at the offset
// of the trusted data pointer of a regexp literal. The two values must not be
// merged in a Phi.

// Make the initial JSRegExp map unstable.
const unstable = /z/;
unstable.extra = 1;

let steps = 0;
function keepGoing() {
  return (++steps % 3) !== 0;
}
%NeverOptimizeFunction(keepGoing);

// C has lastIndex at the offset of the data field of a JSRegExp.
class C {
  constructor(v) {
    this.lastIndex = v;
  }
}
const c = new C(1);
c.lastIndex = 'b';

// F has the instance size of a JSRegExp and lastIndex at the same offset, so
// that both maps share one arm of the store. Adding lastIndex transitions the
// map, which makes the map of the receiver a loop Phi.
function F(full) {
  this.p0 = 1;
  this.p1 = 2;
  if (full) this.lastIndex = 1;
}
for (let i = 0; i < 20; i++) new F(true);
const f = new F(true);
f.lastIndex = 'y';

function store(o) {
  while (keepGoing()) {
    o.lastIndex = undefined;
  }
}

function literal(deopt) {
  const re = /a+/g;
  store(re);
  if (deopt) {
    // Unreached during warmup, so this is an eager deopt.
    return [re];
  }
  return 0;
}

%PrepareFunctionForOptimization(store);
%PrepareFunctionForOptimization(literal);
for (const o of [c, new F(false), f, /a/g]) {
  steps = 0;
  store(o);
}
steps = 0;
literal(false);
steps = 0;
literal(false);

%OptimizeFunctionOnNextCall(literal);
steps = 0;
assertEquals(0, literal(false));
assertOptimized(literal);

steps = 0;
const [re] = literal(true);
assertUnoptimized(literal);
gc();
assertTrue(re instanceof RegExp);
assertEquals('a+', re.source);
assertEquals('g', re.flags);
assertEquals(undefined, re.lastIndex);

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev
// Flags: --optimize-on-next-call-optimizes-to-maglev
// Flags: --no-dict-property-const-folding

const ns = {};
for (let i = 0; i < 1150; i++) {
  ns['p_' + i] = i;
}
ns.val = 10;
ns.fn = x => x + 1;

assertFalse(%HasFastProperties(ns));
if (%IsDictPropertyConstTrackingEnabled()) {
  assertTrue(%HasOwnConstDataProperty(ns, 'val'));
  assertTrue(%HasOwnConstDataProperty(ns, 'fn'));
}

function readVal() {
  return ns.val;
}

function readFn() {
  return ns.fn;
}

%PrepareFunctionForOptimization(readVal);
%PrepareFunctionForOptimization(readFn);
const fn1 = ns.fn;
for (let i = 0; i < 20; i++) {
  assertEquals(10, readVal());
  assertEquals(fn1, readFn());
}

%OptimizeFunctionOnNextCall(readVal);
%OptimizeFunctionOnNextCall(readFn);
assertEquals(10, readVal());
assertEquals(fn1, readFn());
assertOptimized(readVal);
assertOptimized(readFn);

// Overwriting kConst properties must not deoptimize when
// --no-dict-property-const-folding is active.
const fn2 = x => x + 2;
ns.val = 20;
ns.fn = fn2;
assertEquals(20, readVal());
assertEquals(fn2, readFn());
assertOptimized(readVal);
assertOptimized(readFn);

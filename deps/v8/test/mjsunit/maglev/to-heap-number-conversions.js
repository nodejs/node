// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --verify-maglev-representation

const h0 = %AllocateHeapNumberWithValue(0);
const h42 = %AllocateHeapNumberWithValue(42);
const hm0 = %AllocateHeapNumberWithValue(-0);
const hnan = %AllocateHeapNumberWithValue(NaN);

const o = {h: 's'};
o.h = {};

function foo(c) {
  let x =
      c === 0 ? h0 : c === 1 ? h42 : c === 2 ? hm0 : c === 3 ? hnan : undefined;
  o.h = x;
  return x | 0;
}

%PrepareFunctionForOptimization(foo);
for (let i = 0; i < 5; i++) foo(i);

%OptimizeFunctionOnNextCall(foo);
assertEquals(0, foo(0));
assertFalse(%IsSmi(o.h));
assertTrue(Object.is(o.h, 0));
%HeapObjectVerify(o);

assertEquals(42, foo(1));
assertFalse(%IsSmi(o.h));
assertEquals(42, o.h);
%HeapObjectVerify(o);

assertEquals(0, foo(2));
assertFalse(%IsSmi(o.h));
assertTrue(Object.is(o.h, -0));
%HeapObjectVerify(o);

assertEquals(0, foo(3));
assertFalse(%IsSmi(o.h));
assertTrue(Number.isNaN(o.h));
%HeapObjectVerify(o);

assertEquals(0, foo(4));
assertFalse(%IsSmi(o.h));
assertEquals(undefined, o.h);
%HeapObjectVerify(o);

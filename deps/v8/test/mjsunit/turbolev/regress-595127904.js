// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

const kHeap77 = %AllocateHeapNumberWithValue(77);
const a = {f: 1};
a.f = 's';
const b = {p: 0, f: 's', h: 's'};
b.f = {};
b.h = {};

function nop() {
  let s = 1;
  s = (s + 1) ^ (s + 2) ^ (s + 3) ^ (s + 4) ^ (s + 5) ^ (s + 6) ^ (s + 7);
  return f;
}

function f(o, n, doRead) {
  let x = n | 0x40000000;
  let w = 0;
  for (let i = 0;; i++) {
    o.f = x;
    if (i >= n) break;
    w ^= x;
    x = i === 0 ? (b.h = x ^ 2) : kHeap77;
  }
  if (doRead) {
    nop();
    b.h = o.f;
  }
  return w ^ x;
}

%PrepareFunctionForOptimization(nop);
%PrepareFunctionForOptimization(f);
f(a, 0, false);
f(b, 2, true);

%OptimizeFunctionOnNextCall(f);
f(b, 2, true);
%HeapObjectVerify(b);
assertEquals(%IsSmi(b.f), %IsSmi(b.h));
assertEquals(77, b.h);

// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-non-eager-loop-peeling

const kHeap42 = %AllocateHeapNumberWithValue(42);

Number.prototype.polyMethod = 123;
const obj1 = {polyMethod() {}};
const proto2 = {polyMethod: 456};
const obj2 = Object.create(proto2);
const goodArg = {prop: 1};

const o = {h: 's'};
o.h = {};

function store(n, limit, index, isObj, alt, arg) {
  const big = index | 0x40000000;
  o.h = big;
  let x = big;
  for (let i = 0; i < n; i++) {
    x = i === 0 ? big : kHeap42;
  }
  for (let j = 0;; j++) {
    %AssertPeeled();
    if (isObj && j === 2) {
      x.polyMethod(arg.prop);
    } else {
      o.h = x;
    }
    if (j >= limit) break;
    x = (j === 1 && isObj) ? alt : (x | j);
  }
  o.h = x;
  return isObj ? 0 : (x | 0);
}

%PrepareFunctionForOptimization(store);
store(1, 2, 1, true, obj1, goodArg);
assertThrows(() => store(1, 2, 1, true, obj2, undefined), TypeError);
assertThrows(() => store(1, 2, 1, true, 1.5, undefined), TypeError);
store(1, 0, 0, false, 0, goodArg);
store(1, 1, 1, false, 0, goodArg);

%OptimizeFunctionOnNextCall(store);
store(1, 1, 1, false, 0, goodArg);

assertEquals(42, store(3, 0, 0, false, 0, goodArg));
%HeapObjectVerify(o);
// Under Maglev-only variants or 32-bit-Smi builds (where 0x40000000 is a Smi),
// o.h generalizes to Tagged so a Smi 42 is legitimate; Turbolev on 31-bit-Smi
// builds must keep it a HeapNumber.
if (isTurboFanned(store) && !%IsSmi(0x40000000)) assertFalse(%IsSmi(o.h));
assertEquals(42, o.h);

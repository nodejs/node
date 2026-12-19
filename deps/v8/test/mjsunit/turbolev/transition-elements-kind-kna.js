// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

function getAt(dummy) {
  let x = 0;
  if (dummy === null) {
    x += 1; x += 2; x += 3; x += 4; x += 5;
    x += 6; x += 7; x += 8; x += 9; x += 10;
    x += 11; x += 12; x += 13; x += 14; x += 15;
    x += 16; x += 17; x += 18; x += 19; x += 20;
    x += 21; x += 22; x += 23; x += 24; x += 25;
  }
  return x === 999 ? Array.prototype.pop : Array.prototype.at;
}

function foo(arr, val) {
  let s = arr[0];
  // Emits TransitionElementsKindOrCheckMap (PACKED_SMI -> PACKED_ELEMENTS).
  arr[0] = val;
  // Non-eagerly inlines getAt, then reduces fn.call(arr, 0) to Array.at in
  // MaglevGraphOptimizer. KNA must reflect the transitioned target map so the
  // reduced Array.at checks PACKED_ELEMENTS rather than deopting on PACKED_SMI.
  const fn = getAt(val);
  return s + (fn.call(arr, 0) === val ? 1 : 0);
}

const obj = { x: 1 };
%PrepareFunctionForOptimization(getAt);
%PrepareFunctionForOptimization(foo);
getAt(obj);
getAt(obj);
foo([1, 2], obj);
foo([1, 2], obj);

%OptimizeFunctionOnNextCall(foo);
assertEquals(2, foo([1, 2], obj));
assertOptimized(foo);

function bar(arr, val, doAt) {
  // Emits TransitionElementsKind (HOLEY_SMI -> HOLEY_ELEMENTS) via polymorphic
  // Array.prototype.push seeing {HOLEY_SMI_ELEMENTS, PACKED_ELEMENTS}.
  arr.push(val);
  if (!doAt) return 0;
  // Non-eagerly inlines getAt, then reduces fn.call(arr, 3) to Array.at in
  // MaglevGraphOptimizer. KNA must include HOLEY_ELEMENTS rather than keeping
  // stale {HOLEY_SMI_ELEMENTS, PACKED_ELEMENTS} and deopting.
  const fn = getAt(val);
  return fn.call(arr, 3) === val ? 1 : 0;
}

%PrepareFunctionForOptimization(bar);
bar([1, , 2], 3, false);
bar([obj, obj], obj, true);
bar([1, , 2], obj, true);

%OptimizeFunctionOnNextCall(bar);
assertEquals(1, bar([1, , 2], obj, true));
assertOptimized(bar);

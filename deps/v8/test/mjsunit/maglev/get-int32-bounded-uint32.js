// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --turbolev --maglev-range-verification

// Off-heap TypedArrays (> JSTypedArray::kMaxSizeInHeap) exercise
// LoadUnsignedIntConstantTypedArrayElement; parameters exercise dynamic
// LoadUnsignedIntTypedArrayElement.
const kConstU8 = new Uint8Array(new ArrayBuffer(128));
kConstU8[0] = 0;
kConstU8[1] = 255;

const kConstU8C = new Uint8ClampedArray(new ArrayBuffer(128));
kConstU8C[0] = 0;
kConstU8C[1] = 255;

const kConstU16 = new Uint16Array(new ArrayBuffer(128));
kConstU16[0] = 0;
kConstU16[1] = 65535;

const kConstU32 = new Uint32Array(new ArrayBuffer(128));
kConstU32[0] = 1;
kConstU32[1] = 0x7fffffff;
kConstU32[2] = 0x80000000;
kConstU32[3] = 0xffffffff;

// 1. Bounded unsigned TypedArray loads (Uint8, Uint8Clamped, Uint16) convert to
// Int32 via UnsafeUint32ToInt32 in MaglevReducer::GetInt32.
(function TestBoundedTypedArrayLoads() {
  function incConst(i) {
    return (kConstU8[i] + 1) + (kConstU8C[i] + 1) + (kConstU16[i] + 1);
  }
  %PrepareFunctionForOptimization(incConst);
  assertEquals(3, incConst(0));
  assertEquals(256 + 256 + 65536, incConst(1));
  %OptimizeFunctionOnNextCall(incConst);
  assertEquals(3, incConst(0));
  assertEquals(256 + 256 + 65536, incConst(1));

  function incDynamic(u8, u8c, u16, i) {
    return (u8[i] + 1) + (u8c[i] + 1) + (u16[i] + 1);
  }
  const u8 = new Uint8Array([0, 255]);
  const u8c = new Uint8ClampedArray([0, 255]);
  const u16 = new Uint16Array([0, 65535]);
  %PrepareFunctionForOptimization(incDynamic);
  assertEquals(3, incDynamic(u8, u8c, u16, 0));
  assertEquals(256 + 256 + 65536, incDynamic(u8, u8c, u16, 1));
  %OptimizeFunctionOnNextCall(incDynamic);
  assertEquals(3, incDynamic(u8, u8c, u16, 0));
  assertEquals(256 + 256 + 65536, incDynamic(u8, u8c, u16, 1));
})();

// 2. Constant non-zero logical right shifts (including masked shift > 31) fit
// in [0, INT32_MAX] and use UnsafeUint32ToInt32, including at 0x7fffffff.
(function TestBoundedShiftRightLogical() {
  function subOneShift1(x) {
    return (x >>> 1) - 1;
  }
  %PrepareFunctionForOptimization(subOneShift1);
  assertEquals(0, subOneShift1(2));
  assertEquals(5, subOneShift1(12));
  %OptimizeFunctionOnNextCall(subOneShift1);
  assertEquals(-1, subOneShift1(0));
  assertEquals(0x3ffffffe, subOneShift1(0x7fffffff));
  assertEquals(0x7ffffffe, subOneShift1(-1));
  assertEquals(0x3fffffff, subOneShift1(-0x80000000));

  function addOneShift33(x) {
    // 33 & 31 === 1 -> range [0, 0x7fffffff].
    return (x >>> 33) + 1;
  }
  %PrepareFunctionForOptimization(addOneShift33);
  assertEquals(1, addOneShift33(0));
  assertEquals(2, addOneShift33(2));
  %OptimizeFunctionOnNextCall(addOneShift33);
  assertEquals(0x40000000, addOneShift33(0x7fffffff));
  // 0x7fffffff + 1 still overflows Int32 and must deopt cleanly.
  assertEquals(0x80000000, addOneShift33(-1));
})();

// 3. Unbounded Uint32 values (Uint32Array, zero/masked-zero shift, variable
// shift) must retain CheckedUint32ToInt32 and not wrap >= 0x80000000 negative.
(function TestUnboundedUint32MustStillCheck() {
  function incConstU32(i) {
    return kConstU32[i] + 1;
  }
  %PrepareFunctionForOptimization(incConstU32);
  assertEquals(2, incConstU32(0));
  assertEquals(2, incConstU32(0));
  %OptimizeFunctionOnNextCall(incConstU32);
  assertEquals(2, incConstU32(0));
  assertEquals(0x80000001, incConstU32(2));
  assertEquals(0x100000000, incConstU32(3));

  function incShift0(x) {
    return (x >>> 0) + 1;
  }
  %PrepareFunctionForOptimization(incShift0);
  assertEquals(1, incShift0(0));
  assertEquals(2, incShift0(1));
  %OptimizeFunctionOnNextCall(incShift0);
  assertEquals(0x80000001, incShift0(-0x80000000));
  assertEquals(0x100000000, incShift0(-1));

  function incShift32(x) {
    // 32 & 31 === 0 -> range [0, UINT32_MAX].
    return (x >>> 32) + 1;
  }
  %PrepareFunctionForOptimization(incShift32);
  assertEquals(1, incShift32(0));
  assertEquals(2, incShift32(1));
  %OptimizeFunctionOnNextCall(incShift32);
  assertEquals(0x80000001, incShift32(-0x80000000));
  assertEquals(0x100000000, incShift32(-1));

  function incVarShift(x, s) {
    return (x >>> s) + 1;
  }
  %PrepareFunctionForOptimization(incVarShift);
  assertEquals(2, incVarShift(2, 1));
  assertEquals(3, incVarShift(4, 1));
  %OptimizeFunctionOnNextCall(incVarShift);
  assertEquals(2, incVarShift(2, 1));
  assertEquals(0x100000000, incVarShift(-1, 0));
})();

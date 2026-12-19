// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --mock-arraybuffer-allocator

// Uint32 from unsigned right shift.
function testShift(x) {
  return Math.clz32(x >>> 0);
}

%PrepareFunctionForOptimization(testShift);
assertEquals(32, testShift(0));
assertEquals(31, testShift(1));
assertEquals(0, testShift(-1));

%OptimizeMaglevOnNextCall(testShift);
assertEquals(0, testShift(-1));
assertEquals(0, testShift(-2));
assertEquals(31, testShift(1));
assertEquals(32, testShift(0));
assertMaglevved(testShift);

// Uint32 from Uint32Array load.
const u32 = new Uint32Array([0x80000000, 0xffffffff, 1, 0]);
function testTypedArray(arr, i) {
  return Math.clz32(arr[i]);
}

%PrepareFunctionForOptimization(testTypedArray);
assertEquals(0, testTypedArray(u32, 0));
assertEquals(31, testTypedArray(u32, 2));

%OptimizeMaglevOnNextCall(testTypedArray);
assertEquals(0, testTypedArray(u32, 0));
assertEquals(0, testTypedArray(u32, 1));
assertEquals(31, testTypedArray(u32, 2));
assertEquals(32, testTypedArray(u32, 3));
assertMaglevved(testTypedArray);

// Uint32Constant > INT32_MAX via inlining.
function toUint32(x) {
  return x >>> 0;
}
function testConstUint32() {
  return Math.clz32(toUint32(-1));
}

%PrepareFunctionForOptimization(toUint32);
%PrepareFunctionForOptimization(testConstUint32);
assertEquals(0xffffffff, toUint32(-1));
assertEquals(0, testConstUint32());

%OptimizeMaglevOnNextCall(testConstUint32);
assertEquals(0, testConstUint32());
assertMaglevved(testConstUint32);

// IntPtr inputs exceeding INT32_MAX (and UINT32_MAX) on 64-bit platforms.
if (%Is64Bit()) {
  const ab = new ArrayBuffer(0x100000001);
  const taSmall = new Uint8Array(8);
  const ta2G = new Uint8Array(ab, 0, 0x80000000);
  const ta4G = new Uint8Array(ab, 0, 0x100000000);
  const ta4G1 = new Uint8Array(ab);

  // Dynamic LoadTypedArrayLength.
  function testTypedArrayLength(ta) {
    return Math.clz32(ta.length);
  }

  %PrepareFunctionForOptimization(testTypedArrayLength);
  assertEquals(28, testTypedArrayLength(taSmall));
  assertEquals(0, testTypedArrayLength(ta2G));

  %OptimizeMaglevOnNextCall(testTypedArrayLength);
  assertEquals(28, testTypedArrayLength(taSmall));
  assertEquals(0, testTypedArrayLength(ta2G));
  assertEquals(32, testTypedArrayLength(ta4G));
  assertEquals(31, testTypedArrayLength(ta4G1));
  assertMaglevved(testTypedArrayLength);

  // Constant IntPtrConstant > INT32_MAX / UINT32_MAX.
  function testConstTypedArrayLength2G() {
    return Math.clz32(ta2G.length);
  }
  function testConstTypedArrayLength4G() {
    return Math.clz32(ta4G.length);
  }

  %PrepareFunctionForOptimization(testConstTypedArrayLength2G);
  assertEquals(0, testConstTypedArrayLength2G());
  %OptimizeMaglevOnNextCall(testConstTypedArrayLength2G);
  assertEquals(0, testConstTypedArrayLength2G());
  assertMaglevved(testConstTypedArrayLength2G);

  %PrepareFunctionForOptimization(testConstTypedArrayLength4G);
  assertEquals(32, testConstTypedArrayLength4G());
  %OptimizeMaglevOnNextCall(testConstTypedArrayLength4G);
  assertEquals(32, testConstTypedArrayLength4G());
  assertMaglevved(testConstTypedArrayLength4G);

  // Dynamic LoadDataViewByteLength.
  const dv2G = new DataView(ab, 0, 0x80000000);
  const dv4G = new DataView(ab, 0, 0x100000000);
  const dv4G1 = new DataView(ab);
  function testDataViewByteLength(dv) {
    return Math.clz32(dv.byteLength);
  }

  %PrepareFunctionForOptimization(testDataViewByteLength);
  assertEquals(0, testDataViewByteLength(dv2G));

  %OptimizeMaglevOnNextCall(testDataViewByteLength);
  assertEquals(0, testDataViewByteLength(dv2G));
  assertEquals(32, testDataViewByteLength(dv4G));
  assertEquals(31, testDataViewByteLength(dv4G1));
  assertMaglevved(testDataViewByteLength);
}

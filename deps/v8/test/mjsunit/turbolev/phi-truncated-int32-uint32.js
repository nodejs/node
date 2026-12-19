// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// Ensure kUint32 and {kInt32, kUint32} phis with only kTruncatedInt32 uses
// untag to TruncatedInt32 (via BitcastUint32ToInt32) instead of widening to
// Float64.

const u32 = new Uint32Array([0x80000000, 0xffffffff, 0x7fffffff, 42]);

// {kUint32} only -> untags to TruncatedInt32.
function testUint32Only(cond) {
  let x;
  if (cond) {
    x = u32[0];
  } else {
    x = u32[1];
  }
  return x | 0;
}

// {kInt32, kUint32} -> untags to TruncatedInt32.
function testInt32AndUint32(cond, a) {
  let x;
  if (cond) {
    x = (a + 1) | 0;
  } else {
    x = u32[0];
  }
  return x | 0;
}

%PrepareFunctionForOptimization(testUint32Only);
assertEquals(-2147483648, testUint32Only(true));
assertEquals(-1, testUint32Only(false));
%OptimizeFunctionOnNextCall(testUint32Only);
assertEquals(-2147483648, testUint32Only(true));
assertEquals(-1, testUint32Only(false));
assertOptimized(testUint32Only);

%PrepareFunctionForOptimization(testInt32AndUint32);
assertEquals(-2147483648, testInt32AndUint32(false, 1));
assertEquals(2, testInt32AndUint32(true, 1));
assertEquals(-2, testInt32AndUint32(true, -3));
%OptimizeFunctionOnNextCall(testInt32AndUint32);
assertEquals(-2147483648, testInt32AndUint32(false, 1));
assertEquals(2, testInt32AndUint32(true, 1));
assertEquals(-2, testInt32AndUint32(true, -3));
assertOptimized(testInt32AndUint32);

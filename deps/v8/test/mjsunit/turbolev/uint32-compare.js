// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan

function Uint32LessThan(a, b) {
  return (a >>> 0) < (b >>> 0);
}

%PrepareFunctionForOptimization(Uint32LessThan);
assertTrue(Uint32LessThan(0x7fffffff, 0x80000000));
assertFalse(Uint32LessThan(0x80000000, 0x7fffffff));
%OptimizeFunctionOnNextCall(Uint32LessThan);
assertTrue(Uint32LessThan(0x7fffffff, 0x80000000));
assertFalse(Uint32LessThan(0x80000000, 0x7fffffff));
assertFalse(Uint32LessThan(0xffffffff, 0));
assertTrue(Uint32LessThan(0, 0xffffffff));
assertFalse(Uint32LessThan(0xffffffff, 0xffffffff));
assertOptimized(Uint32LessThan);

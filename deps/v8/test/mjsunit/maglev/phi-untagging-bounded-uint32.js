// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --maglev-range-verification

// Top-level off-heap TypedArrays (> JSTypedArray::kMaxSizeInHeap) so Maglev
// emits LoadUnsignedIntConstantTypedArrayElement in addition to the dynamic
// LoadUnsignedIntTypedArrayElement paths below.
const kConstU8 = new Uint8Array(new ArrayBuffer(128));
kConstU8[0] = 0;
kConstU8[1] = 127;
kConstU8[2] = 255;

const kConstU8C = new Uint8ClampedArray(new ArrayBuffer(128));
kConstU8C[0] = 0;
kConstU8C[1] = 200;
kConstU8C[2] = 255;

const kConstU16 = new Uint16Array(new ArrayBuffer(128));
kConstU16[0] = 0;
kConstU16[1] = 32768;
kConstU16[2] = 65535;

const kConstU32 = new Uint32Array(new ArrayBuffer(128));
kConstU32[0] = 0;
kConstU32[1] = 0x7fffffff;
kConstU32[2] = 0x80000000;
kConstU32[3] = 0xffffffff;

// 1. Bounded Uint32 loop Phi via Int32ShiftRightLogical (shift > 0) untags to
// Int32 via UnsafeUint32ToInt32 instead of widening to Float64 or staying
// tagged, including at the INT32_MAX (0x7fffffff) boundary.
(function TestBoundedShiftRightLogicalLoopPhi() {
  function popcountShiftLoop(x) {
    let v = x >>> 1;  // Range [0, 0x7fffffff] (Int32).
    let count = 0;
    while (v > 0) {
      count += v & 1;
      v = v >>> 1;
    }
    return count;
  }
  %PrepareFunctionForOptimization(popcountShiftLoop);
  assertEquals(0, popcountShiftLoop(0));
  assertEquals(3, popcountShiftLoop(0b1110));
  assertEquals(30, popcountShiftLoop(0x7ffffffe));
  %OptimizeFunctionOnNextCall(popcountShiftLoop);
  assertEquals(30, popcountShiftLoop(0x7ffffffe));
  assertEquals(1, popcountShiftLoop(0x40000000));
  assertEquals(0, popcountShiftLoop(1));
  assertOptimized(popcountShiftLoop);

  // 0xffffffff >>> 1 = INT32_MAX (0x7fffffff); verify both deopt from Smi
  // feedback and re-optimized execution at [0x40000000, 0x7fffffff] plus edge
  // number inputs (-0, NaN, -1, INT32_MIN).
  assertEquals(31, popcountShiftLoop(0xffffffff));
  %OptimizeFunctionOnNextCall(popcountShiftLoop);
  assertEquals(31, popcountShiftLoop(0xffffffff));
  assertEquals(1, popcountShiftLoop(0x80000000));
  assertEquals(0, popcountShiftLoop(-0));
  assertEquals(0, popcountShiftLoop(NaN));
  assertEquals(31, popcountShiftLoop(-1));
  assertEquals(1, popcountShiftLoop(-0x80000000));
  assertOptimized(popcountShiftLoop);

  // Peeled loop with a merge Phi backedge where one branch is bounded `>>> 1`
  // and another branch is unbounded `>>> 0`: speculative Int32 untagging must
  // still deopt cleanly at the backedge guard if `u >>> 0` produces > INT32_MAX
  // (and `v > 0` must stay true rather than wrapping negative).
  function makePeeledMixedBackedge() {
    return function peeledMixedBackedge(x, takeUnbounded, u) {
      let v = x >>> 1;
      let sum = 0;
      for (let i = 0; i < 4; i++) {
        if (v > 0) sum += 1;
        if (takeUnbounded && i === 2) {
          v = u >>> 0;
        } else {
          v = v >>> 1;
        }
      }
      return v + sum;
    };
  }

  // Warm `u >>> 0` with HeapNumber 2.5 (truncating to Smi 2) so `u >>> 0` gets
  // kNumber feedback on both 31-bit and 32-bit Smi builds and does not deopt
  // on CheckedSmiUntag(u) before reaching the backedge guard.
  const peeledHeap = makePeeledMixedBackedge();
  %PrepareFunctionForOptimization(peeledHeap);
  assertEquals(3, peeledHeap(0b1100, false, 0x80000000));
  assertEquals(5, peeledHeap(0b1100, true, 2));
  assertEquals(5, peeledHeap(0b1100, true, 2.5));
  %OptimizeFunctionOnNextCall(peeledHeap);
  assertEquals(3, peeledHeap(0b1100, false, 0x80000000));
  assertEquals(5, peeledHeap(0b1100, true, 2));
  assertOptimized(peeledHeap);
  // i=0: v=6>0 (sum=1), v=3; i=1: v=3>0 (sum=2), v=1;
  // i=2: v=1>0 (sum=3), v=0x80000001; i=3: v=0x80000001>0 (sum=4),
  // v=0x40000000 -> return 0x40000004.
  assertEquals(0x40000004, peeledHeap(0b1100, true, 0x80000001));

  // Negative Smi `u = -1` produces 0xffffffff from `u >>> 0` even without a
  // HeapNumber input.
  const peeledNegSmi = makePeeledMixedBackedge();
  %PrepareFunctionForOptimization(peeledNegSmi);
  assertEquals(3, peeledNegSmi(0b1100, false, 0));
  assertEquals(5, peeledNegSmi(0b1100, true, 2));
  assertEquals(5, peeledNegSmi(0b1100, true, 2.5));
  %OptimizeFunctionOnNextCall(peeledNegSmi);
  assertEquals(5, peeledNegSmi(0b1100, true, 2));
  assertOptimized(peeledNegSmi);
  // i=2: v=(-1)>>>0 = 0xffffffff; i=3: v>0 (sum=4), v=0x7fffffff -> 0x80000003.
  assertEquals(0x80000003, peeledNegSmi(0b1100, true, -1));
})();

// 2. Unbounded Uint32 loop Phi (`>>> 0`, range [0, 0xffffffff]) MUST NOT untag
// to Int32, preserving unsigned values > INT32_MAX.
(function TestUnboundedUint32LoopPhiStaysExact() {
  function incrementUint32Loop(start, n) {
    let v = start >>> 0;
    for (let i = 0; i < n; i++) {
      v = (v + 1) >>> 0;
    }
    return v;
  }
  %PrepareFunctionForOptimization(incrementUint32Loop);
  assertEquals(5, incrementUint32Loop(2, 3));
  assertEquals(0x80000002, incrementUint32Loop(0x7fffffff, 3));
  // Warm with > INT32_MAX so `start >>> 0` collects kNumber feedback on
  // 32-bit Smi (non-pointer-compressed) builds as well as 31-bit Smi builds.
  assertEquals(0x80000001, incrementUint32Loop(0x80000000, 1));
  %OptimizeFunctionOnNextCall(incrementUint32Loop);
  assertEquals(0x80000002, incrementUint32Loop(0x7fffffff, 3));
  assertEquals(0xffffffff, incrementUint32Loop(0xfffffffd, 2));
  assertEquals(0, incrementUint32Loop(0xffffffff, 1));
  assertEquals(0x80000000, incrementUint32Loop(0x80000000, 0));
  assertEquals(0xffffffff, incrementUint32Loop(-1, 0));
  assertEquals(0x80000000, incrementUint32Loop(-0x80000000, 0));
  assertEquals(0, incrementUint32Loop(-0, 0));
  assertEquals(0, incrementUint32Loop(NaN, 0));
  assertOptimized(incrementUint32Loop);
})();

// 3. Bounded Uint8/Uint8Clamped/Uint16 TypedArray loads (both dynamic and
// constant off-heap) untag to Int32 Phis, while Uint32Array loads with values
// > INT32_MAX stay exact.
(function TestUnsignedTypedArrayPhiUntagging() {
  const u8 = new Uint8Array([0, 127, 255]);
  const u8c = new Uint8ClampedArray([0, 200, 255]);
  const u16 = new Uint16Array([0, 32768, 65535]);
  const u32 = new Uint32Array([0, 0x7fffffff, 0x80000000, 0xffffffff]);

  // Pass arrays as parameters so builds with v8_typed_array_max_size_in_heap=0
  // still exercise dynamic LoadUnsignedIntTypedArrayElement.
  function sumSmallUnsigned(a8, a8c, a16, n) {
    let acc = 0;
    for (let i = 0; i < n; i++) {
      let b = (i & 1) ? a8[i % 3] : a16[i % 3];
      let c = (i & 2) ? a8c[i % 3] : b;
      acc = (acc + c) | 0;
    }
    return acc;
  }
  // n=9 exercises i=8 (i%3=2, i&1=0, i&2=0) -> u16[2] = 65535 (kMaxUInt16).
  const kExpectedSum9 = 0 + 127 + 255 + 0 + 32768 + 255 + 0 + 200 + 65535;
  %PrepareFunctionForOptimization(sumSmallUnsigned);
  assertEquals(kExpectedSum9, sumSmallUnsigned(u8, u8c, u16, 9));
  assertEquals(kExpectedSum9, sumSmallUnsigned(u8, u8c, u16, 9));
  %OptimizeFunctionOnNextCall(sumSmallUnsigned);
  assertEquals(kExpectedSum9, sumSmallUnsigned(u8, u8c, u16, 9));
  assertOptimized(sumSmallUnsigned);

  function sumConstSmallUnsigned(n) {
    let acc = 0;
    for (let i = 0; i < n; i++) {
      let b = (i & 1) ? kConstU8[i % 3] : kConstU16[i % 3];
      let c = (i & 2) ? kConstU8C[i % 3] : b;
      acc = (acc + c) | 0;
    }
    return acc;
  }
  %PrepareFunctionForOptimization(sumConstSmallUnsigned);
  assertEquals(kExpectedSum9, sumConstSmallUnsigned(9));
  assertEquals(kExpectedSum9, sumConstSmallUnsigned(9));
  %OptimizeFunctionOnNextCall(sumConstSmallUnsigned);
  assertEquals(kExpectedSum9, sumConstSmallUnsigned(9));
  assertOptimized(sumConstSmallUnsigned);

  function mergeUint32ArrayExact(a32, cond, i) {
    let v = cond ? a32[i] : 10;
    return v + 1;
  }
  %PrepareFunctionForOptimization(mergeUint32ArrayExact);
  assertEquals(1, mergeUint32ArrayExact(u32, true, 0));
  assertEquals(11, mergeUint32ArrayExact(u32, false, 0));
  %OptimizeFunctionOnNextCall(mergeUint32ArrayExact);
  assertEquals(0x80000000, mergeUint32ArrayExact(u32, true, 1));
  %OptimizeFunctionOnNextCall(mergeUint32ArrayExact);
  assertEquals(0x80000001, mergeUint32ArrayExact(u32, true, 2));
  assertEquals(0x100000000, mergeUint32ArrayExact(u32, true, 3));
  assertEquals(11, mergeUint32ArrayExact(u32, false, 3));
  assertOptimized(mergeUint32ArrayExact);

  function mergeConstUint32ArrayExact(cond, i) {
    let v = cond ? kConstU32[i] : 10;
    return v + 1;
  }
  %PrepareFunctionForOptimization(mergeConstUint32ArrayExact);
  assertEquals(1, mergeConstUint32ArrayExact(true, 0));
  assertEquals(11, mergeConstUint32ArrayExact(false, 0));
  %OptimizeFunctionOnNextCall(mergeConstUint32ArrayExact);
  assertEquals(0x100000000, mergeConstUint32ArrayExact(true, 3));
  %OptimizeFunctionOnNextCall(mergeConstUint32ArrayExact);
  assertEquals(0x80000000, mergeConstUint32ArrayExact(true, 1));
  assertEquals(0x80000001, mergeConstUint32ArrayExact(true, 2));
  assertEquals(0x100000000, mergeConstUint32ArrayExact(true, 3));
  assertOptimized(mergeConstUint32ArrayExact);
})();

// 4. Int32ShiftRightLogical::range() shift-amount masking and non-constant
// shift fallback. Combining a bitwise use (`v & 1`) with an exact arithmetic
// use (`+ v`) drives MaglevPhiRepresentationSelector to untag bounded Uint32
// Phis to Int32 (UnsafeUint32ToInt32) while keeping unbounded ones Float64.
(function TestShiftRightLogicalRangeEdgeCases() {
  // shift & 0x1f == 0 (32 and -32) must stay unbounded Range::Uint32().
  function maskedZeroShifts(x, cond) {
    let v = cond ? (x >>> 32) : (x >>> -32);
    return (v & 1) + v;
  }
  %PrepareFunctionForOptimization(maskedZeroShifts);
  assertEquals(2, maskedZeroShifts(1, true));
  assertEquals(2, maskedZeroShifts(1, false));
  assertEquals(0x80000000, maskedZeroShifts(0x80000000, true));
  assertEquals(0x80000000, maskedZeroShifts(0x80000000, false));
  %OptimizeFunctionOnNextCall(maskedZeroShifts);
  assertEquals(0x80000000, maskedZeroShifts(0x80000000, true));
  assertEquals(0x100000000, maskedZeroShifts(-1, true));
  assertEquals(0x80000000, maskedZeroShifts(0x80000000, false));
  assertEquals(0x100000000, maskedZeroShifts(-1, false));
  assertOptimized(maskedZeroShifts);

  // shift & 0x1f > 0: 31 -> [0, 1], -1 & 0x1f == 31 -> [0, 1],
  // 33 & 0x1f == 1 -> [0, 0x7fffffff].
  function maskedNonZeroShifts(x, kind) {
    let v;
    if (kind === 0) {
      v = x >>> 31;
    } else if (kind === 1) {
      v = x >>> -1;
    } else {
      v = x >>> 33;
    }
    return (v & 1) + v;
  }
  %PrepareFunctionForOptimization(maskedNonZeroShifts);
  assertEquals(2, maskedNonZeroShifts(-1, 0));
  assertEquals(2, maskedNonZeroShifts(0x80000000, 0));
  assertEquals(2, maskedNonZeroShifts(-1, 1));
  assertEquals(0x80000000, maskedNonZeroShifts(-1, 2));
  assertEquals(0x40000000, maskedNonZeroShifts(0x80000000, 2));
  %OptimizeFunctionOnNextCall(maskedNonZeroShifts);
  assertEquals(0, maskedNonZeroShifts(0x7fffffff, 0));
  assertEquals(2, maskedNonZeroShifts(0x80000000, 0));
  assertEquals(2, maskedNonZeroShifts(-1, 1));
  assertEquals(0x80000000, maskedNonZeroShifts(-1, 2));
  assertEquals(0x40000000, maskedNonZeroShifts(-0x80000000, 2));
  assertOptimized(maskedNonZeroShifts);

  // Variable shift falls back to Range::Uint32(), even when warmed with y = 1.
  // Use `v + 1` (0x7fffffff + 1 = 0x80000000) so feedback becomes kNumber on
  // 32-bit Smi builds without needing a y = 0 warmup call.
  function variableShiftPhi(x, y, cond) {
    let v = cond ? (x >>> y) : 0;
    return v + 1;
  }
  %PrepareFunctionForOptimization(variableShiftPhi);
  assertEquals(0x80000000, variableShiftPhi(-1, 1, true));
  assertEquals(0x40000001, variableShiftPhi(0x80000000, 1, true));
  assertEquals(1, variableShiftPhi(0, 1, false));
  %OptimizeFunctionOnNextCall(variableShiftPhi);
  assertEquals(0x100000000, variableShiftPhi(-1, 0, true));
  assertEquals(0x100000000, variableShiftPhi(-1, 32, true));
  assertEquals(0x80000001, variableShiftPhi(-0x80000000, 0, true));
  assertEquals(0x80000000, variableShiftPhi(-1, 1, true));
  assertOptimized(variableShiftPhi);
})();

// 5. Mixed Phi representations combining bounded Uint32 with signed Int32,
// Float64, undefined (HoleyFloat64), and inlined constant Uint32 boundaries.
(function TestMixedPhiRepresentations() {
  // Bounded Uint32 + negative signed Int32 -> Int32 Phi.
  function mergeWithNegativeInt32(x, y, cond) {
    let v = cond ? (x >>> 1) : (y | 0);
    return (v & 1) + v;
  }
  %PrepareFunctionForOptimization(mergeWithNegativeInt32);
  assertEquals(0x80000000, mergeWithNegativeInt32(-1, 0, true));
  assertEquals(0x80000000, mergeWithNegativeInt32(0xffffffff, 0, true));
  assertEquals(0, mergeWithNegativeInt32(0, -1, false));
  assertEquals(-0x80000000, mergeWithNegativeInt32(0, -0x80000000, false));
  %OptimizeFunctionOnNextCall(mergeWithNegativeInt32);
  assertEquals(0x80000000, mergeWithNegativeInt32(-1, 0, true));
  assertEquals(0x80000000, mergeWithNegativeInt32(0xffffffff, 0, true));
  assertEquals(0, mergeWithNegativeInt32(0, -1, false));
  assertEquals(-0x80000000, mergeWithNegativeInt32(0, -0x80000000, false));
  assertOptimized(mergeWithNegativeInt32);

  // Bounded Uint32 + Float64 -> Float64 Phi (UntagConversionInput kFloat64).
  function mergeWithFloat64(x, cond) {
    let v = cond ? (x >>> 1) : 1.5;
    return v + 0.5;
  }
  %PrepareFunctionForOptimization(mergeWithFloat64);
  assertEquals(0x7fffffff + 0.5, mergeWithFloat64(-1, true));
  assertEquals(2.0, mergeWithFloat64(0, false));
  %OptimizeFunctionOnNextCall(mergeWithFloat64);
  assertEquals(0x7fffffff + 0.5, mergeWithFloat64(-1, true));
  assertEquals(2.0, mergeWithFloat64(0, false));
  assertOptimized(mergeWithFloat64);

  // Bounded Uint32 + undefined -> HoleyFloat64 Phi.
  const u8 = new Uint8Array([0, 255]);
  function mergeWithUndefined(a, i, cond) {
    let v = cond ? a[i] : undefined;
    return v + 1;
  }
  %PrepareFunctionForOptimization(mergeWithUndefined);
  assertEquals(256, mergeWithUndefined(u8, 1, true));
  assertTrue(Number.isNaN(mergeWithUndefined(u8, 1, false)));
  assertTrue(Number.isNaN(mergeWithUndefined(u8, 5, true)));
  %OptimizeFunctionOnNextCall(mergeWithUndefined);
  assertEquals(1, mergeWithUndefined(u8, 0, true));
  assertEquals(256, mergeWithUndefined(u8, 1, true));
  assertTrue(Number.isNaN(mergeWithUndefined(u8, 1, false)));
  assertTrue(Number.isNaN(mergeWithUndefined(u8, 5, true)));
  assertOptimized(mergeWithUndefined);

  // Inlined Uint32 boundary constants (0x7fffffff vs 0x80000000) via
  // parameterized helpers so the parser does not constant-fold them before
  // Maglev inlining.
  function shrHelper(a, b) { return a >>> b; }
  function mergeInlinedBoundedUint32(cond) {
    let v = cond ? shrHelper(-1, 1) : 0;
    return (v & 1) + v;
  }
  function mergeInlinedUnboundedUint32(cond) {
    let v = cond ? shrHelper(-0x80000000, 0) : 0;
    return (v & 1) + v;
  }
  %PrepareFunctionForOptimization(shrHelper);
  %PrepareFunctionForOptimization(mergeInlinedBoundedUint32);
  %PrepareFunctionForOptimization(mergeInlinedUnboundedUint32);
  assertEquals(0x80000000, mergeInlinedBoundedUint32(true));
  assertEquals(0, mergeInlinedBoundedUint32(false));
  assertEquals(0x80000000, mergeInlinedUnboundedUint32(true));
  assertEquals(0, mergeInlinedUnboundedUint32(false));
  %OptimizeFunctionOnNextCall(mergeInlinedBoundedUint32);
  %OptimizeFunctionOnNextCall(mergeInlinedUnboundedUint32);
  assertEquals(0x80000000, mergeInlinedBoundedUint32(true));
  assertEquals(0, mergeInlinedBoundedUint32(false));
  assertEquals(0x80000000, mergeInlinedUnboundedUint32(true));
  assertEquals(0, mergeInlinedUnboundedUint32(false));
  assertOptimized(mergeInlinedBoundedUint32);
  assertOptimized(mergeInlinedUnboundedUint32);
})();

// 6. BitcastInt32ToUint32::range() must not forward negative Int32 ranges
// (negative indices wrap to [0x80000000, 0xffffffff] in unsigned bounds checks)
// while UnsafeInt32ToUint32 handles non-negative ranges like StringLength.
(function TestBitcastInt32ToUint32BoundsCheck() {
  function testStringAtNoSpec(fn, inBoundsExpected, oobExpected) {
    %PrepareFunctionForOptimization(fn);
    assertEquals(inBoundsExpected, fn('abc', 0));
    assertEquals(inBoundsExpected, fn('abc', 0.5));
    %OptimizeFunctionOnNextCall(fn);
    // Trigger OOB deopt so re-optimization disables bounds-check speculation
    // and emits BranchIfUint32Compare over BitcastInt32ToUint32(index) and
    // UnsafeInt32ToUint32(length).
    assertEquals(oobExpected, fn('abc', 5));
    %OptimizeFunctionOnNextCall(fn);
    assertEquals(inBoundsExpected, fn('abc', 0));
    assertEquals(oobExpected, fn('abc', 3));
    assertEquals(oobExpected, fn('abc', -1));
    assertOptimized(fn);
    // TurboFan may deopt once on INT32_MIN (-0x80000000) before keeping it opt.
    assertEquals(oobExpected, fn('abc', -0x80000000));
    %OptimizeFunctionOnNextCall(fn);
    assertEquals(inBoundsExpected, fn('abc', 0));
    assertEquals(oobExpected, fn('abc', 3));
    assertEquals(oobExpected, fn('abc', -1));
    assertEquals(oobExpected, fn('abc', -0x80000000));
    assertOptimized(fn);
  }
  testStringAtNoSpec((s, i) => s.charAt(i | 0), 'a', '');
  testStringAtNoSpec((s, i) => s.charCodeAt(i | 0), 97, NaN);
  testStringAtNoSpec((s, i) => s.codePointAt(i | 0), 97, undefined);

  function testStringAtNegConst(fn, oobExpected) {
    %PrepareFunctionForOptimization(fn);
    assertEquals(oobExpected, fn('abc'));
    %OptimizeFunctionOnNextCall(fn);
    assertEquals(oobExpected, fn('abc'));
    %OptimizeFunctionOnNextCall(fn);
    assertEquals(oobExpected, fn('abc'));
    assertOptimized(fn);
  }
  testStringAtNegConst(s => s.charAt(-1), '');
  testStringAtNegConst(s => s.charCodeAt(-1), NaN);
  testStringAtNegConst(s => s.codePointAt(-1), undefined);

  function keyedStringLoad(s, i) {
    return s[i | 0];
  }
  %PrepareFunctionForOptimization(keyedStringLoad);
  assertEquals('b', keyedStringLoad('abc', 1));
  assertEquals('b', keyedStringLoad('abc', 1.5));
  %OptimizeFunctionOnNextCall(keyedStringLoad);
  assertEquals(undefined, keyedStringLoad('abc', 5));
  %OptimizeFunctionOnNextCall(keyedStringLoad);
  assertEquals('a', keyedStringLoad('abc', 0));
  assertEquals(undefined, keyedStringLoad('abc', 3));
  // Negative indices eagerly deopt CheckedInt32ToUint32 on keyed string load.
  assertEquals(undefined, keyedStringLoad('abc', -1));
  assertEquals(undefined, keyedStringLoad('abc', -0x80000000));
})();

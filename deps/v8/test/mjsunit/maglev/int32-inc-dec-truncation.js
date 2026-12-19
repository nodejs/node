// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --maglev-truncation

const kInt32Max = 0x7fffffff;
const kInt32Min = -0x80000000;

// `x + 1` / `x - 1` (folded to Int32{Inc,Dec}rementWithOverflow) and `++x` /
// `--x` drop their overflow checks when consumed only with ToInt32 semantics.
(function testIncDecIdentityAndMask() {
  const incFns = [
    function inc_or0(x) { return ((x | 0) + 1) | 0; },
    function inc_xor0(x) { return ((x | 0) + 1) ^ 0; },
    function inc_shl0(x) { return ((x | 0) + 1) << 0; },
    function inc_shr0(x) { return ((x | 0) + 1) >> 0; },
    function inc_andm1(x) { return ((x | 0) + 1) & -1; },
    function preinc_or0(x) { x = x | 0; return (++x) | 0; },
  ];
  for (const fn of incFns) {
    %PrepareFunctionForOptimization(fn);
    fn(1.5);
    fn(2.5);
    %OptimizeMaglevOnNextCall(fn);
    assertEquals(kInt32Min, fn(kInt32Max));
    assertMaglevved(fn);
  }

  const decFns = [
    function dec_or0(x) { return ((x | 0) - 1) | 0; },
    function dec_xor0(x) { return ((x | 0) - 1) ^ 0; },
    function dec_shl0(x) { return ((x | 0) - 1) << 0; },
    function dec_shr0(x) { return ((x | 0) - 1) >> 0; },
    function dec_andm1(x) { return ((x | 0) - 1) & -1; },
    function predec_or0(x) { x = x | 0; return (--x) | 0; },
  ];
  for (const fn of decFns) {
    %PrepareFunctionForOptimization(fn);
    fn(1.5);
    fn(2.5);
    %OptimizeMaglevOnNextCall(fn);
    assertEquals(kInt32Max, fn(kInt32Min));
    assertMaglevved(fn);
  }

  function inc_mask(x) { return ((x | 0) + 1) & 0xff; }
  %PrepareFunctionForOptimization(inc_mask);
  inc_mask(1.5);
  inc_mask(2.5);
  %OptimizeMaglevOnNextCall(inc_mask);
  assertEquals(0, inc_mask(kInt32Max));
  assertMaglevved(inc_mask);

  function dec_mask(x) { return ((x | 0) - 1) & 0xff; }
  %PrepareFunctionForOptimization(dec_mask);
  dec_mask(1.5);
  dec_mask(2.5);
  %OptimizeMaglevOnNextCall(dec_mask);
  assertEquals(0xff, dec_mask(kInt32Min));
  assertMaglevved(dec_mask);
})();

// Truncation propagates through Int32{Inc,Dec}rementWithOverflow to the
// additive operation underneath.
(function testPropagateThroughIncDec() {
  function add_inc(a, b) {
    return (((a | 0) + (b | 0)) + 1) | 0;
  }
  %PrepareFunctionForOptimization(add_inc);
  add_inc(1.5, 2.5);
  add_inc(3.5, 4.5);
  %OptimizeMaglevOnNextCall(add_inc);
  assertEquals(kInt32Min + 1, add_inc(kInt32Max, 1));
  assertMaglevved(add_inc);

  function sub_dec(a, b) {
    return (((a | 0) - (b | 0)) - 1) | 0;
  }
  %PrepareFunctionForOptimization(sub_dec);
  sub_dec(5.5, 2.5);
  sub_dec(7.5, 1.5);
  %OptimizeMaglevOnNextCall(sub_dec);
  assertEquals(kInt32Max - 1, sub_dec(kInt32Min, 1));
  assertMaglevved(sub_dec);
})();

// Untruncated uses must keep the overflow check.
(function testObservedIncDec() {
  function inc_observed(x) {
    let y = (x | 0) + 1;
    return [y | 0, y];
  }
  %PrepareFunctionForOptimization(inc_observed);
  inc_observed(1.5);
  inc_observed(2.5);
  %OptimizeMaglevOnNextCall(inc_observed);
  assertEquals([kInt32Min, 0x80000000], inc_observed(kInt32Max));

  function dec_observed(x) {
    let y = (x | 0) - 1;
    return [y | 0, y];
  }
  %PrepareFunctionForOptimization(dec_observed);
  dec_observed(1.5);
  dec_observed(2.5);
  %OptimizeMaglevOnNextCall(dec_observed);
  assertEquals([kInt32Max, -0x80000001], dec_observed(kInt32Min));

  function preinc_observed(x) {
    x = x | 0;
    return [(++x) | 0, x];
  }
  %PrepareFunctionForOptimization(preinc_observed);
  preinc_observed(1.5);
  preinc_observed(2.5);
  %OptimizeMaglevOnNextCall(preinc_observed);
  assertEquals([kInt32Min, 0x80000000], preinc_observed(kInt32Max));
})();

// GetMaxExactValue must count the implicit +/-1 operand of increment/decrement:
// (2^26 - 1) * 2^27 + (2^26 - 1) * 2 == 2^53 - 2. Adding 2 hits 2^53 (exact);
// adding 3 hits 2^53 + 1, which rounds to 2^53 in double (ToInt32 == 0, not 1).
(function testExactBoundAtTwoTo53() {
  function inc_to_2_53(x, y) {
    let s = (x & 0x03ffffff) * 0x08000000 + (y & 0x03ffffff) * 2;
    return ((s + 1) + 1) | 0;
  }
  %PrepareFunctionForOptimization(inc_to_2_53);
  inc_to_2_53(1, 1);
  inc_to_2_53(2, 2);
  %OptimizeMaglevOnNextCall(inc_to_2_53);
  assertEquals(0, inc_to_2_53(0x03ffffff, 0x03ffffff));
  assertMaglevved(inc_to_2_53);

  function inc_past_2_53(x, y) {
    let s = (x & 0x03ffffff) * 0x08000000 + (y & 0x03ffffff) * 2;
    return (((s + 1) + 1) + 1) | 0;
  }
  %PrepareFunctionForOptimization(inc_past_2_53);
  inc_past_2_53(1, 1);
  inc_past_2_53(2, 2);
  %OptimizeMaglevOnNextCall(inc_past_2_53);
  assertEquals(0, inc_past_2_53(0x03ffffff, 0x03ffffff));

  function dec_past_neg_2_53(x, y) {
    let s = (x & 0x03ffffff) * -0x08000000 + (y & 0x03ffffff) * -2;
    return (((s - 1) - 1) - 1) | 0;
  }
  %PrepareFunctionForOptimization(dec_past_neg_2_53);
  dec_past_neg_2_53(1, 1);
  dec_past_neg_2_53(2, 2);
  %OptimizeMaglevOnNextCall(dec_past_neg_2_53);
  assertEquals(0, dec_past_neg_2_53(0x03ffffff, 0x03ffffff));
})();

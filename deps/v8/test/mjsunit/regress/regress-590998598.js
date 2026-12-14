// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// A negated class matching only non-surrogate BMP code points skips desugaring,
// so its stored ranges may still include a range starting outside the BMP.

{
  // The upper BMP page is checked through a lookup table.
  const re = /[^\uff81\uff83\uff85\uff87\u{10000}-\u{10ffff}\ud800-\udfff]a/u;
  assertEquals(["\u1234a"], re.exec("\u1234a"));
  assertEquals(["\uff80a"], re.exec("\uff80a"));
  assertNull(re.exec("\uff81a"));
  assertEquals(["\uff82a"], re.exec("\uff82a"));
  assertNull(re.exec("\uff87a"));
  assertEquals(["\uff90a"], re.exec("\uff90a"));
  assertEquals(["\uffffa"], re.exec("\uffffa"));
  assertNull(re.exec("\ud800a"));
  assertNull(re.exec("\u{10000}a"));
  assertEquals(["ba"], re.exec("ba"));
}

{
  const re = /a[^\u0000-\udfff\ue001\ue003\ue005\ue007\u{10000}-\u{10ffff}]/u;
  assertEquals(["a\ue000"], re.exec("a\ue000"));
  assertNull(re.exec("a\ue001"));
  assertEquals(["a\ue100"], re.exec("a\ue100"));
  assertEquals(["a\uffff"], re.exec("a\uffff"));
  assertNull(re.exec("ab"));
  assertNull(re.exec("a\u{10ffff}"));
}

{
  const re = /a[^\ud800-\udfff\uff01\uff03\uff05\uff07\u{10000}-\u{10ffff}]/u;
  assertEquals(["a\uff00"], re.exec("a\uff00"));
  assertNull(re.exec("a\uff01"));
  assertEquals(["a\uff90"], re.exec("a\uff90"));
  assertEquals(["ab"], re.exec("ab"));
}

{
  // Only the non-BMP range lies above the surrogates.
  const re = /a[^\u0000-\udfff\u{10000}-\u{10ffff}]/u;
  assertEquals(["a\ue000"], re.exec("a\ue000"));
  assertEquals(["a\uffff"], re.exec("a\uffff"));
  assertNull(re.exec("a\udfff"));
  assertNull(re.exec("a\u{10000}"));
  assertNull(re.exec("ab"));
}

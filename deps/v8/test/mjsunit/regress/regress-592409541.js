// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// A negated class with more than 16 ranges (including one starting outside the
// BMP) is checked via a range array in native code.

const re = /a[^\u0001\u0003\u0005\u0007\u0009\u000b\u000d\u000f\u0011\u0013\u0015\u0017\u0019\u001b\u001d\u001f\ud800-\udfff\u{10000}-\u{10ffff}]/u;

assertEquals(["a\u0100"], re.exec("a\u0100"));
assertEquals(["a\u0000"], re.exec("\u0100a\u0000"));
assertNull(re.exec("\u0100a\u0001"));
assertEquals(["a\u0002"], re.exec("\u0100a\u0002"));
assertNull(re.exec("\u0100a\u001f"));
assertEquals(["a\u0020"], re.exec("\u0100a\u0020"));
assertEquals(["a\ud7ff"], re.exec("a\ud7ff"));
assertNull(re.exec("a\ud800"));
assertNull(re.exec("a\udfff"));
assertEquals(["a\ue000"], re.exec("a\ue000"));
assertEquals(["a\uffff"], re.exec("a\uffff"));
assertNull(re.exec("a\u{10000}"));
assertNull(re.exec("a\u{10ffff}"));
// One-byte subjects.
assertEquals(["ab"], re.exec("ab"));
assertNull(re.exec("a\u0001"));

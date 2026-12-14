// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// The complement of a class ending at U+10FFFE is U+10FFFF.

assertTrue(/[^\u{0}-\u{10fffe}]/u.test("\u{10ffff}"));
assertFalse(/[^\u{0}-\u{10fffe}]/u.test("\u{10fffe}"));
assertFalse(/[^\u{0}-\u{10fffe}]/u.test("a"));
assertTrue(/[^\u{0}-\u{10fffe}]/v.test("\u{10ffff}"));
assertFalse(/[^\u{0}-\u{10fffe}]/v.test("\u{10fffe}"));
assertTrue(/^[^\u{0}-\u{10fffe}]$/u.test("\u{10ffff}"));
assertFalse(/^[^\u{0}-\u{10fffe}]$/u.test("\udbff"));
assertFalse(/[^\u{0}-\u{10fffe}]/u.test("\udfff"));

// Adjacent to another atom.
assertEquals(["a\u{10ffff}"], /a[^\u0080-\u{10fffe}]/u.exec("a\u{10ffff}"));
assertEquals(["ab"], /a[^\u0080-\u{10fffe}]/u.exec("ab"));
assertNull(/a[^\u0080-\u{10fffe}]/u.exec("a\u{10fffe}"));
assertNull(/a[^\u0080-\u{10fffe}]/u.exec("a\u0080"));
assertEquals(["a\u{10ffff}"],
             /a[^\ud800-\udfff\u{10000}-\u{10fffe}]/u.exec("a\u{10ffff}"));
assertNull(/a[^\ud800-\udfff\u{10000}-\u{10fffe}]/u.exec("a\u{10fffe}"));
assertEquals(["a\uffff"],
             /a[^\ud800-\udfff\u{10000}-\u{10fffe}]/u.exec("a\uffff"));

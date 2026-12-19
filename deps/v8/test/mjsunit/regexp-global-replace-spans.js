// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Exercise single-pass span replacement in StringReplaceGlobalRegExpWithString
// across 1-byte/2-byte combinations, substitution patterns, simple_replace,
// empty matches, unused 2-byte inputs, overflow, and SmallVector (>32 spans).
// All replacements include '$' so dispatch bypasses the CSA
// RegExpReplaceGlobalSimpleString fast path.

// 1-byte subject + 1-byte replacement with captures, $$, $&, $`, $', named.
assertEquals(
    "k=[foo]&v=[bar]&end",
    "k={{foo}}&v={{bar}}&end".replace(/\{\{([a-z]+)\}\}/g, "[$1]"));
assertEquals(
    "$a(a)b$c(c)",
    "abc".replace(/([ac])/g, "$$$1($&)"));
assertEquals(
    "<|a|bc>b<ab|c|>",
    "abc".replace(/[ac]/g, "<$`|$&|$'>"));
assertEquals(
    "x=10,y=20",
    "x:10,y:20".replace(/(?<k>[a-z]):(?<v>\d+)/g, "$<k>=$<v>"));

// Optional unmatched capture produces empty span without corrupting neighbors.
assertEquals(
    "a[]b[1]c",
    "a:b:1c".replace(/:(\d)?/g, "[$1]"));

// Empty matches and adjacent subject slices (via Apply and simple_replace).
assertEquals("abc", "abc".replace(/(?:)(x)?/g, "$1"));
assertEquals("-$a-$b-$c-$", "abc".replace(/(?:)/g, "-$$"));
assertEquals("$xa$xb$xc$x", "abc".replace(/(?:)/g, "$x"));
assertEquals("foobar", "foobar".replace(/(foo)(bar)/g, "$1$2"));

// Result reducing entirely to empty string (total_len == 0).
assertEquals("", "aaaa".replace(/a+(b)?/g, "$1"));

// 1-byte / 2-byte cross combinations via CompiledReplacement::Apply and
// simple_replace.
assertEquals(
    "a\u03b11b\u03b12c",
    "a1b2c".replace(/(\d)/g, "\u03b1$1"));
assertEquals(
    "a\u03b1$xb\u03b1$xc",
    "a1b2c".replace(/\d/g, "\u03b1$x"));
assertEquals(
    "\u03b1[1]\u03b2[2]\u03b3",
    "\u03b11\u03b22\u03b3".replace(/(\d)/g, "[$1]"));
assertEquals(
    "\u03b1\u26031\u03b2\u26032\u03b3",
    "\u03b11\u03b22\u03b3".replace(/(\d)/g, "\u2603$1"));

// Unused 2-byte inputs keep a 1-byte result.
const unusedTwoByteRep = "a1b2".replace(/(?<\u03b1>\d)/g, "$<\u03b1>");
assertEquals("a1b2", unusedTwoByteRep);
assertTrue(%StringIsOneByteRepresentation(unusedTwoByteRep));

const unusedTwoByteSubj = "\u03b1\u03b2".replace(/[\u03b1\u03b2]/g, "x$$");
assertEquals("x$x$", unusedTwoByteSubj);
assertTrue(%StringIsOneByteRepresentation(unusedTwoByteSubj));

// Overflow past String::kMaxLength throws RangeError.
assertThrows(
    () => "a".repeat(4100).replace(/a/g, "x".repeat(1 << 18) + "$$"),
    RangeError);

// >40 matches exercises SmallVector<ReplaceSpan, 32> heap spill on both widths.
const many1 = Array.from({length: 50}, (_, i) => `k${i}={{v${i}}}`).join("&");
const expected1 =
    Array.from({length: 50}, (_, i) => `k${i}=[v${i}]`).join("&");
assertEquals(expected1, many1.replace(/\{\{([a-z0-9]+)\}\}/g, "[$1]"));

const many2 =
    Array.from({length: 50}, (_, i) => `\u03b1${i}={{v${i}}}`).join("&");
const expected2 =
    Array.from({length: 50}, (_, i) => `\u03b1${i}=\u2603v${i}`).join("&");
assertEquals(
    expected2, many2.replace(/\{\{([a-z0-9]+)\}\}/g, "\u2603$1"));

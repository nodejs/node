// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --expose-externalize-string

// Uncached external strings, like Blink's ParkableString script sources, have
// no cached data pointer. Code that reads their characters directly has to ask
// the resource for them.

const kOneByte = 'function foo(a, b) { return a + b; } // abcdef 0123456789';
const kTwoByte = kOneByte + ' ሴ噸';

function makeStrings() {
  const one = createUncachedExternalString(kOneByte);
  const two = createUncachedExternalString(kTwoByte);
  assertTrue(%StringIsOneByteRepresentation(one));
  assertFalse(%StringIsOneByteRepresentation(two));
  return [
    [one, kOneByte],
    [two, kTwoByte],
    // Slices are SlicedStrings with an uncached external parent.
    [one.slice(9), kOneByte.slice(9)],
    [two.slice(9), kTwoByte.slice(9)],
  ];
}

function optimize(f, ...args) {
  %PrepareFunctionForOptimization(f);
  f(...args);
  f(...args);
  %OptimizeFunctionOnNextCall(f);
  return f(...args);
}

(function TestRegExpExec() {
  for (const [s, expected] of makeStrings()) {
    assertEquals(/return (\w) \+ (\w)/.exec(expected),
                 /return (\w) \+ (\w)/.exec(s));
    assertEquals(/\d+/.exec(expected)[0], /\d+/.exec(s)[0]);
    assertNull(/xyz/.exec(s));
    assertTrue(/abc/.test(s));
    assertFalse(/abd/.test(s));
    assertEquals(expected.match(/[ab]/g), s.match(/[ab]/g));
    assertEquals(expected.replace(/a/g, 'A'), s.replace(/a/g, 'A'));
  }
})();

(function TestStickyRegExpWithQuickCheck() {
  // A tokenizer loop: most attempts fail on the first character, which the
  // quick-check filters reject.
  function tokenize(s) {
    const word = /\w+/y;
    const space = /\s+/y;
    const punct = /[(){};,+\/]/y;
    const tokens = [];
    let i = 0;
    while (i < s.length) {
      let m;
      for (const re of [word, space, punct]) {
        re.lastIndex = i;
        if (m = re.exec(s)) break;
      }
      if (!m) {
        tokens.push(s[i]);
        i++;
        continue;
      }
      tokens.push(m[0]);
      i += m[0].length;
    }
    return tokens;
  }
  for (const [s, expected] of makeStrings()) {
    assertEquals(tokenize(expected), tokenize(s));
    assertEquals(tokenize(expected), optimize(tokenize, s));
  }
})();

(function TestSubstring() {
  for (const [s, expected] of makeStrings()) {
    // Short substrings are copied rather than sliced.
    for (let i = 0; i + 5 <= s.length; i += 7) {
      assertEquals(expected.substring(i, i + 5), s.substring(i, i + 5));
    }
    assertEquals(expected.substring(3), s.substring(3));
  }
})();

(function TestSplit() {
  for (const [s, expected] of makeStrings()) {
    assertEquals(expected.split(''), s.split(''));
  }
})();

(function TestToLowerCase() {
  for (const [s, expected] of makeStrings()) {
    assertEquals(expected.toLowerCase(), s.toLowerCase());
  }
  // Only short strings are lowered in CSA.
  assertEquals('foobar', createUncachedExternalString('FooBar').toLowerCase());
})();

(function TestCharCodeAt() {
  function codes(s) {
    let result = [];
    for (let i = 0; i < s.length; i++) {
      result.push(s.charCodeAt(i), s.codePointAt(i), s[i]);
    }
    return result;
  }
  for (const [s, expected] of makeStrings()) {
    assertEquals(codes(expected), codes(s));
    assertEquals(codes(expected), optimize(codes, s));
  }
})();

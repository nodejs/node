// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --use-icu4x-normalizer

assertEquals(String.prototype.normalize.length, 0);
assertEquals(String.prototype.propertyIsEnumerable("normalize"), false);

assertEquals('', ''.normalize());
assertEquals('hello\u0000foobar', 'hello\u0000foobar'.normalize('NFC'));

var testRealUseCases = function() {
  // Vietnamese legacy text, old Windows 9x / non-Unicode applications use
  // windows-1258 code page, which is neither precomposed, nor decomposed.
  assertEquals('ti\u00ea\u0301ng Vi\u00ea\u0323t'.normalize('NFKD'),
   'ti\u1ebfng Vi\u1ec7t'.normalize('NFKD')); // all precomposed

  // Various kinds of spaces
  assertEquals('Google\u0020Maps'.normalize('NFKD'), // normal space
    'Google\u00a0Maps'.normalize('NFKD')); // non-breaking space
  assertEquals('Google\u0020Maps'.normalize('NFKD'), // normal space
    'Google\u2002Maps'.normalize('NFKD')); // en-space
  assertEquals('Google\u0020Maps'.normalize('NFKD'), // normal space
    'Google\u2003Maps'.normalize('NFKD')); // em-space
  assertEquals('Google\u0020Maps'.normalize('NFKD'), // normal space
    'Google\u3000Maps'.normalize('NFKC')); // ideographic space

  // Latin small ligature "fi"
  assertEquals('fi'.normalize('NFKD'), '\ufb01'.normalize('NFKD'));

  // ŀ, Latin small L with middle dot, used in Catalan and often represented
  // as decomposed for non-Unicode environments ( l + ·)
  assertEquals('l\u00b7'.normalize('NFKD'), '\u0140'.normalize('NFKD'));

  // Legacy text, Japanese narrow Kana (MS-DOS & Win 3.x time)
  assertEquals('\u30d1\u30bd\u30b3\u30f3'.normalize('NFKD'), // パソコン  :  wide
    '\uff8a\uff9f\uff7f\uff7a\uff9d'.normalize('NFKD')); // ﾊﾟｿｺﾝ  :  narrow
  // Also for Japanese, Latin fullwidth forms vs. ASCII
  assertEquals('ABCD'.normalize('NFKD'),
    '\uff21\uff22\uff23\uff24'.normalize('NFKD')); // ＡＢＣＤ, fullwidth
}();

var testEdgeCases = function() {
  // Make sure we throw RangeError, as the standard requires.
  assertThrows('"".normalize(1234)', RangeError);
  assertThrows('"".normalize("BAD")', RangeError);

  // The standard does not say what kind of exceptions we should throw, so we
  // will not be specific. But we still test that we throw errors.
  assertThrows('s.normalize()'); // s is not defined
  assertThrows('var s = null; s.normalize()');
  assertThrows('var s = undefined; s.normalize()');
  assertThrows('var s = 1234; s.normalize()'); // no normalize for non-strings
}();

var testData = [
  // org, default, NFC, NFD, NKFC, NKFD
  ['\u00c7', // Ç : Combining sequence, Latin 1
    '\u00c7', '\u0043\u0327',
    '\u00c7', '\u0043\u0327'],
  ['\u0218', // Ș : Combining sequence, non-Latin 1
    '\u0218', '\u0053\u0326',
    '\u0218', '\u0053\u0326'],
  ['\uac00', // 가 : Hangul
    '\uac00', '\u1100\u1161',
    '\uac00', '\u1100\u1161'],
  ['\uff76', // ｶ : Narrow Kana
    '\uff76', '\uff76',
    '\u30ab', '\u30ab'],
  ['\u00bc', // ¼ : Fractions
    '\u00bc', '\u00bc',
    '\u0031\u2044\u0034', '\u0031\u2044\u0034'],
  ['\u01c6', // ǆ  : Latin ligature
    '\u01c6', '\u01c6',
    '\u0064\u017e', '\u0064\u007a\u030c'],
  ['s\u0307\u0323', // s + dot above + dot below, ordering of combining marks
    '\u1e69', 's\u0323\u0307',
    '\u1e69', 's\u0323\u0307'],
  ['\u3300', // ㌀ : Squared characters
    '\u3300', '\u3300',
    '\u30a2\u30d1\u30fc\u30c8', // アパート
    '\u30a2\u30cf\u309a\u30fc\u30c8'], // アパート
  ['\ufe37', // ︷ : Vertical forms
    '\ufe37', '\ufe37',
    '{' , '{'],
  ['\u2079', // ⁹ : superscript 9
    '\u2079', '\u2079',
    '9', '9'],
  ['\ufee5\ufee6\ufee7\ufee8', // Arabic forms
    '\ufee5\ufee6\ufee7\ufee8', '\ufee5\ufee6\ufee7\ufee8',
    '\u0646\u0646\u0646\u0646', '\u0646\u0646\u0646\u0646'],
  ['\u2460', // ① : Circled
    '\u2460', '\u2460',
    '1', '1'],
  ['\u210c', // ℌ : Font variants
    '\u210c', '\u210c',
    'H', 'H'],
  ['\u2126', // Ω : Singleton, OHM sign vs. Greek capital letter OMEGA
    '\u03a9', '\u03a9',
    '\u03a9', '\u03a9'],
  ['\ufdfb', // Long ligature, ARABIC LIGATURE JALLAJALALOUHOU
    '\ufdfb', '\ufdfb',
    '\u062C\u0644\u0020\u062C\u0644\u0627\u0644\u0647',
    '\u062C\u0644\u0020\u062C\u0644\u0627\u0644\u0647']
];

var testArray = function() {
  var kNFC = 1, kNFD = 2, kNFKC = 3, kNFKD = 4;
  for (var i = 0; i < testData.length; ++i) {
    // the original, NFC and NFD should normalize to the same thing
    for (var column = 0; column < 3; ++column) {
      var str = testData[i][column];
      assertEquals(str.normalize(), testData[i][kNFC]); // defaults to NFC
      assertEquals(str.normalize('NFC'), testData[i][kNFC]);
      assertEquals(str.normalize('NFD'), testData[i][kNFD]);
      assertEquals(str.normalize('NFKC'), testData[i][kNFKC]);
      assertEquals(str.normalize('NFKD'), testData[i][kNFKD]);
    }
  }
}();

// Already-normalized inputs are returned as-is (fast paths).
(function testAlreadyNormalized() {
  assertEquals('plain ascii', 'plain ascii'.normalize('NFKD'));
  assertEquals('caf\u00e9', 'caf\u00e9'.normalize('NFC'));  // Latin-1
  assertEquals('caf\u00e9', 'caf\u00e9'.normalize('NFKC'));  // Latin-1
  assertEquals('\u4e2d\u6587', '\u4e2d\u6587'.normalize('NFD'));  // Two-byte
})();

// Latin-1 (one-byte) strings that change under normalization.
(function testOneByte() {
  assertEquals('cafe\u0301', 'caf\u00e9'.normalize('NFD'));
  assertEquals('abc 1\u20444', 'abc\u00a0\u00bc'.normalize('NFKC'));
  assertEquals('x 2', 'x\u00a0\u00b2'.normalize('NFKD'));
  assertEquals('A\u0300bc', '\u00c0bc'.normalize('NFD'));
})();

// Strings that exceed the inline buffer capacity and require buffer growth
// during normalization.
(function testLongStrings() {
  // One-byte expanding beyond inline capacity (each \u00e9 -> 2 code units).
  var longLatin1 = '\u00e9'.repeat(200);
  assertEquals('e\u0301'.repeat(200), longLatin1.normalize('NFD'));
  assertEquals(longLatin1, longLatin1.normalize('NFC'));

  // Two-byte with a long normalized prefix and an expanding suffix.
  var longPrefix = '\u4e2d'.repeat(100);
  var expandingSuffix = '\ufdfb'.repeat(50);
  var expectedSuffix = '\u062C\u0644\u0020\u062C\u0644\u0627\u0644\u0647'
                           .repeat(50);
  assertEquals(longPrefix + expectedSuffix,
               (longPrefix + expandingSuffix).normalize('NFKC'));
  assertEquals(longPrefix + 'e\u0301'.repeat(100),
               (longPrefix + '\u00e9'.repeat(100)).normalize('NFD'));
})();

// Only the unnormalized suffix of a two-byte string needs work; the
// normalized prefix must be preserved.
(function testNormalizedPrefix() {
  var prefix = '\u4e2d\u6587 prefix ';
  assertEquals(prefix + '\u00e9', (prefix + 'e\u0301').normalize('NFC'));
  assertEquals(prefix + 'e\u0301', (prefix + '\u00e9').normalize('NFD'));
  assertEquals(prefix + 'fi', (prefix + '\ufb01').normalize('NFKC'));
})();

// Surrogate pairs are normalized like any other code point.
(function testSurrogatePairs() {
  // U+1D15E MUSICAL SYMBOL HALF NOTE decomposes to U+1D157 U+1D165.
  assertEquals('\ud834\udd57\ud834\udd65', '\ud834\udd5e'.normalize('NFD'));
  assertEquals('\ud834\udd57\ud834\udd65', '\ud834\udd5e'.normalize('NFC'));
  // U+1D400 MATHEMATICAL BOLD CAPITAL A is compatibility-equivalent to A.
  assertEquals('A', '\ud835\udc00'.normalize('NFKC'));
})();

// Lone surrogates are mapped to U+FFFD rather than preserved, see
// https://github.com/unicode-org/icu4x/issues/8594.
(function testLoneSurrogates() {
  assertEquals('\ufffd', '\ud800'.normalize('NFC'));
  assertEquals('\ufffd', '\udc00'.normalize('NFD'));
  assertEquals('\ufffd\u00e1\ufffd', '\ud800a\u0301\udc00'.normalize('NFC'));
  assertEquals('\ufffda\u0301\ufffd', '\udc00\u00e1\ud800'.normalize('NFD'));
  assertEquals('e\u0301\ufffde\u0301', '\u00e9\ud800\u00e9'.normalize('NFD'));
  assertEquals('\u00e9\ufffd\u00e9', 'e\u0301\ud800e\u0301'.normalize('NFC'));
  // U+FFFD does not combine with a following combining mark.
  assertEquals('\ufffd\u0301', '\ud800\u0301'.normalize('NFC'));
  assertEquals('fi\ufffd\ufffdA', '\ufb01\udbff\udbff\ud835\udc00'
                                      .normalize('NFKC'));
})();

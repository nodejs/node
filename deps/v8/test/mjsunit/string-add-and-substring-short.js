// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-externalize-string --expose-gc

// Test short StringAdd and SubString results across lengths 0..16, all
// encoding pairs, ThinStrings, and ExternalStrings.

function concat(a, b) {
  return a + b;
}

const oneByte = 'abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ';
const twoByte =
    '\u0100\u0101\u0102\u0103\u0104\u0105\u0106\u0107' +
    '\u0108\u0109\u010a\u010b\u010c\u010d\u010e\u010f' +
    '\u0110\u0111\u0112\u0113\u0114\u0115\u0116\u0117' +
    '\u0118\u0119\u011a\u011b\u011c\u011d\u011e\u011f';

function checkConcat(a, b) {
  const res = concat(a, b);
  assertEquals(a.length + b.length, res.length);
  for (let i = 0; i < a.length; i++) {
    assertEquals(a.charCodeAt(i), res.charCodeAt(i));
  }
  for (let i = 0; i < b.length; i++) {
    assertEquals(b.charCodeAt(i), res.charCodeAt(a.length + i));
  }
}

// 1. Exhaustive StringAdd length combinations 0..16 for all 4 encoding pairs.
for (let i = 0; i <= 16; i++) {
  for (let j = 0; j <= 16; j++) {
    const s1a = oneByte.slice(0, i);
    const s1b = oneByte.slice(5, 5 + j);
    const s2a = twoByte.slice(0, i);
    const s2b = twoByte.slice(3, 3 + j);
    checkConcat(s1a, s1b);
    checkConcat(s1a, s2b);
    checkConcat(s2a, s1b);
    checkConcat(s2a, s2b);
  }
}

// 2. Exhaustive SubString for lengths 0..16 and offsets 0..9 across sequential
//    and external one-byte & two-byte strings.
function checkSubstrings(src) {
  for (let from = 0; from <= 9; from++) {
    for (let len = 0; len <= 16; len++) {
      const sub = src.substring(from, from + len);
      assertEquals(len, sub.length);
      for (let k = 0; k < len; k++) {
        assertEquals(src.charCodeAt(from + k), sub.charCodeAt(k));
      }
    }
  }
}

checkSubstrings(oneByte);
checkSubstrings(twoByte);

const extOneByte = createExternalizableString(oneByte);
externalizeString(extOneByte);
checkSubstrings(extOneByte);

const extTwoByte = createExternalizableString(twoByte);
externalizeString(extTwoByte);
checkSubstrings(extTwoByte);

// Also test external two-byte string with ASCII prefix (sliced into one-byte).
const extTwoByteAscii = createExternalizableTwoByteString(oneByte + '\u0100');
externalizeString(extTwoByteAscii);
checkSubstrings(extTwoByteAscii);

// 3. ThinString operands (short & long, one-byte & two-byte).
// Internalizing an equal string first makes the second internalization turn
// the new string into a ThinString.
function makeThin(a, b) {
  const obj = {};
  obj[concat(a, b)] = 1;
  const s = concat(a, b);
  obj[s] = 1;
  return s;
}

const thinOneByteShort = makeThin('ab', 'cd');
const thinOneByteLong = makeThin('abcdefgh', 'ijklmnop');
const thinTwoByteShort = makeThin('\u0100\u0101', '\u0102\u0103');
const thinTwoByteLong = makeThin(
    '\u0100\u0101\u0102\u0103\u0104\u0105\u0106\u0107',
    '\u0108\u0109\u010a\u010b\u010c\u010d\u010e\u010f');

checkConcat(thinOneByteShort, 'xy');
checkConcat('xy', thinOneByteShort);
checkConcat(thinOneByteShort, thinOneByteShort);
checkConcat(thinOneByteLong, 'xyz');
checkConcat('xyz', thinOneByteLong);
checkConcat(thinOneByteLong, thinOneByteLong);
checkConcat(thinTwoByteShort, 'xy');
checkConcat(thinOneByteLong, thinTwoByteLong);
checkConcat(thinTwoByteLong, thinOneByteLong);

// 4. ExternalString concat operands.
const extShort = createExternalizableString('hello');
externalizeString(extShort);
checkConcat(extShort, '!');
checkConcat('!', extShort);
checkConcat(extShort, extOneByte);
checkConcat(extOneByte, extTwoByte);

// 5. Trigger GC to verify heap integrity after short string allocations.
gc();

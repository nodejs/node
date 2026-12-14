// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-externalize-string

// Exercises shared fast JSON key helpers (json::DoNotEscape, NeedsEscape,
// GetOneByteKeyChars, and IsFastKey) across JSON.stringify and JSON.parse
// on kUnknown, kJsonFast, and kJsonSlow maps with sequential, externalized,
// escaped, and two-byte keys.
(function TestFastOneByteAndExternalKeys() {
  const extKey = createExternalizableString('ext_' + 'fast_key');
  try {
    externalizeString(extKey);
  } catch (e) {
  }
  const fastItems = [];
  const expectedItems = [];
  for (let i = 0; i < 6; i++) {
    fastItems.push({
      [extKey]: i,
      a: i + 1,
      longer_fast_key_1234: -(i + 1),
      skipped_undef: i === 0 ? undefined : i,
    });
    const expected = {
      [extKey]: i,
      a: i + 1,
      longer_fast_key_1234: -(i + 1),
    };
    if (i !== 0) expected.skipped_undef = i;
    expectedItems.push(expected);
  }
  const serialized = JSON.stringify(fastItems);
  const parsedOneByte = JSON.parse(serialized);
  assertEquals(expectedItems, parsedOneByte);
  // Also exercise JsonParser<uint16_t> on the same kJsonFast feedback shape
  // with both an unwrapped two-byte string and a wrapped two-byte string.
  const twoByteInput = createExternalizableTwoByteString(serialized);
  assertEquals(expectedItems, JSON.parse(twoByteInput));
  const twoByteWrapped = JSON.parse('{"pad":"\u2603","items":' + serialized + '}');
  assertEquals(expectedItems, twoByteWrapped.items);
})();

(function TestSlowEscapedAndTwoByteKeys() {
  const extTwoByteKey = createExternalizableTwoByteString('\u2603_ext_2b_key');
  try {
    externalizeString(extTwoByteKey);
  } catch (e) {
  }
  const slowEscaped = [];
  const slowTwoByte = [];
  for (let i = 0; i < 6; i++) {
    slowEscaped.push({
      normal_key: i,
      'escaped"key': i + 1,
      'back\\slash_key': i + 2,
      'ctrl\x01key': i === 0 ? undefined : i + 3,
    });
    slowTwoByte.push({
      normal_key: i,
      '\u2603_key': i + 1,
      [extTwoByteKey]: i + 2,
      '\uD800_unpaired': i === 0 ? undefined : i + 3,
    });
  }
  const escapedJson = JSON.stringify(slowEscaped);
  assertEquals(JSON.stringify(JSON.parse(escapedJson)), escapedJson);

  const twoByteJson = JSON.stringify(slowTwoByte);
  assertEquals(JSON.stringify(JSON.parse(twoByteJson)), twoByteJson);

  // Exercise DoNotEscape early exit on skipped-undefined keys as the sole slow
  // key (inside a 4-byte chunk and in the trailing scalar loop).
  const chunkEscape = [
    {'ab"cd_chunk_escape': undefined, ok: 1},
    {'ab"cd_chunk_escape': 2, ok: 3},
  ];
  assertEquals(
      '[{"ok":1},{"ab\\"cd_chunk_escape":2,"ok":3}]',
      JSON.stringify(chunkEscape));

  const tailEscape = [
    {'abcd_tail"': undefined, ok: 1},
    {'abcd_tail"': 2, ok: 3},
  ];
  assertEquals(
      '[{"ok":1},{"abcd_tail\\"":2,"ok":3}]', JSON.stringify(tailEscape));
})();

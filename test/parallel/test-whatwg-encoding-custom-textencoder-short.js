'use strict';

// Tests TextEncoder.prototype.encode() around the short string path.

require('../common');

const assert = require('assert');

const encoder = new TextEncoder();

const inputs = [
  '',
  'a',
  'a'.repeat(32),
  'a'.repeat(33),
  'a'.repeat(63),
  'a'.repeat(64),
  'a'.repeat(65),
  'a'.repeat(31) + 'é',
  'a'.repeat(32) + 'é',
  'a'.repeat(62) + '\xff',
  'a'.repeat(63) + '\xff',
  'a'.repeat(63) + 'é',
  'é' + 'a'.repeat(32),
  'é' + 'a'.repeat(63),
  '\xff'.repeat(32),
  '\xff'.repeat(33),
  'ࠀ'.repeat(64),
  'ğ'.repeat(32),
  'ࠀ'.repeat(32),
  '\u{1F44B}'.repeat(16),
  '\u{1F44B}'.repeat(17),
  '\ud800',
  'a\udc00b',
  'abc\ud83d',
  'a'.repeat(30) + '\ud800',
  'a'.repeat(32) + '\ud800',
  'a'.repeat(63) + '\ud800',
  'a'.repeat(64) + '\ud800' + 'b'.repeat(64),
];

for (const input of inputs) {
  const result = encoder.encode(input);
  const expected = Buffer.from(input, 'utf8');
  assert.strictEqual(Object.getPrototypeOf(result), Uint8Array.prototype);
  assert.strictEqual(result.byteOffset, 0);
  assert.strictEqual(result.buffer.byteLength, expected.length);
  assert.deepStrictEqual(Buffer.from(result), expected);
}

// Verify encodeInto across on-heap and off-heap Uint8Arrays, subarrays,
// lone surrogates, surrogate pair boundaries, and destination truncation,
// including after TurboFan compiles the V8 Fast API call site.
{
  const encodeIntoInputs = [
    '',
    'hello world',
    'a'.repeat(32),
    'a'.repeat(64),
    'a'.repeat(600),
    'a'.repeat(16) + 'é'.repeat(32) + 'b'.repeat(16),
    '\xff'.repeat(40),
    '\xff'.repeat(100),
    'ğ'.repeat(40),
    '日本語'.repeat(30),
    '🚀'.repeat(25),
    'a'.repeat(15) + '🚀' + 'b'.repeat(20),
    '\ud800' + 'a'.repeat(32) + '\udc00' + 'ğ'.repeat(20) + '\ud83d',
    'ğ'.repeat(20) + '\ud800🚀\udc00' + 'ğ'.repeat(20),
  ];

  // Warm up V8 Fast API for both off-heap and on-heap Uint8Arrays.
  const warmDest = new Uint8Array(1024);
  for (let i = 0; i < 5000; i++) {
    const res = encoder.encodeInto('hello ssr html chunk', warmDest);
    assert.strictEqual(res.read, 20);
    assert.strictEqual(res.written, 20);
  }
  for (let i = 0; i < 5000; i++) {
    const onHeap = new Uint8Array(32);
    const res = encoder.encodeInto('hello on-heap', onHeap);
    assert.strictEqual(res.read, 13);
    assert.strictEqual(res.written, 13);
    assert.strictEqual(onHeap[0], 0x68);
    assert.strictEqual(onHeap[12], 0x70);
  }

  for (const input of encodeIntoInputs) {
    const fullExpected = Buffer.from(input, 'utf8');
    const destSizes = [0, 1, 2, 3, 4, 15, 16, 31, 32, 47, 48, 64, 128, 1024];
    for (const size of destSizes) {
      const dest = new Uint8Array(size);
      dest.fill(0xaa);
      const { read, written } = encoder.encodeInto(input, dest);

      // Verify bytes past `written` were never overwritten.
      for (let i = written; i < size; i++) {
        assert.strictEqual(dest[i], 0xaa);
      }

      // Verify exact prefix match against full UTF-8 encoding.
      assert.deepStrictEqual(
        Buffer.from(dest.subarray(0, written)),
        fullExpected.subarray(0, written),
      );
      if (size >= fullExpected.length) {
        assert.strictEqual(read, input.length);
        assert.strictEqual(written, fullExpected.length);
      } else {
        const prefixEncoded = Buffer.from(input.slice(0, read), 'utf8');
        assert.strictEqual(prefixEncoded.length, written);
        assert.deepStrictEqual(
          Buffer.from(dest.subarray(0, written)),
          prefixEncoded,
        );
      }
    }

    // Verify subarray with non-zero byteOffset keeps surrounding sentinel bytes.
    const backing = new Uint8Array(fullExpected.length + 32);
    backing.fill(0x55);
    const view = backing.subarray(16, 16 + fullExpected.length);
    const { read, written } = encoder.encodeInto(input, view);
    assert.strictEqual(read, input.length);
    assert.strictEqual(written, fullExpected.length);
    assert.deepStrictEqual(Buffer.from(view), fullExpected);
    for (let i = 0; i < 16; i++) {
      assert.strictEqual(backing[i], 0x55);
      assert.strictEqual(backing[16 + fullExpected.length + i], 0x55);
    }
  }

  // Detached Uint8Array returns { read: 0, written: 0 }.
  const ab = new ArrayBuffer(16);
  const detached = new Uint8Array(ab);
  new MessageChannel().port1.postMessage(ab, [ab]);
  assert.deepStrictEqual(encoder.encodeInto('hello', detached), {
    read: 0,
    written: 0,
  });
}

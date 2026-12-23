'use strict';

require('../common');
const zlib = require('zlib');
const assert = require('assert');
const { Buffer } = require('buffer');

const kCheck = 0xae8b14860a799888n;

// A bit-by-bit implementation to compare against.
function reference(data, crc = 0n) {
  crc ^= 0xffffffffffffffffn;
  for (const byte of data) {
    crc ^= BigInt(byte);
    for (let i = 0; i < 8; i++) {
      crc = (crc >> 1n) ^ ((crc & 1n) ? 0x9a6c9329ac4bc9b5n : 0n);
    }
  }
  return crc ^ 0xffffffffffffffffn;
}

// The check value of CRC-64/NVME in the catalogue of parametrised CRC
// algorithms, and the test vectors of the NVM Command Set Specification
// for 4096 bytes of data.
{
  assert.strictEqual(zlib.crc64nvme('123456789'), kCheck);
  assert.strictEqual(zlib.crc64nvme(Buffer.from('123456789')), kCheck);
  assert.strictEqual(zlib.crc64nvme('123456789', 0n), kCheck);
  assert.strictEqual(reference(Buffer.from('123456789')), kCheck);

  const ascending = Buffer.alloc(4096);
  const descending = Buffer.alloc(4096);
  for (let i = 0; i < 4096; i++) {
    ascending[i] = i & 0xff;
    descending[i] = 0xff - (i & 0xff);
  }
  const tests = [
    [Buffer.alloc(4096, 0x00), 0x6482d367eb22b64en],
    [Buffer.alloc(4096, 0xff), 0xc0ddba7302eca3acn],
    [ascending, 0x3e729f5f6750449cn],
    [descending, 0x9a2df64b8e9e517en],
  ];
  for (const [data, expected] of tests) {
    assert.strictEqual(zlib.crc64nvme(data), expected);
    assert.strictEqual(zlib.crc64nvme(data, 0n), expected);
  }
}

assert.strictEqual(zlib.crc64nvme(''), 0n);
assert.strictEqual(zlib.crc64nvme(Buffer.alloc(0)), 0n);
assert.strictEqual(zlib.crc64nvme('', 0xffffffffffffffffn),
                   0xffffffffffffffffn);
assert.strictEqual(zlib.crc64nvme(Buffer.alloc(0), 0x123456789abcdef0n),
                   0x123456789abcdef0n);
assert.strictEqual(typeof zlib.crc64nvme('a'), 'bigint');

// Strings are encoded as UTF-8.
{
  const str = 'héllo wörld ✓ 🚀';
  const buf = Buffer.from(str, 'utf8');
  assert.strictEqual(zlib.crc64nvme(str), zlib.crc64nvme(buf));
  assert.strictEqual(zlib.crc64nvme(str), reference(buf));
  assert.strictEqual(zlib.crc64nvme(str, kCheck), reference(buf, kCheck));
}

// Only the bytes covered by the view are used.
{
  const backing = Buffer.from('xx123456789yy');
  const view = backing.subarray(2, 11);
  assert.strictEqual(zlib.crc64nvme(view), kCheck);
  assert.strictEqual(
    zlib.crc64nvme(new Uint8Array(backing.buffer, backing.byteOffset + 2, 9)),
    kCheck);
  assert.strictEqual(
    zlib.crc64nvme(new DataView(backing.buffer, backing.byteOffset + 2, 9)),
    kCheck);
  const words = new Uint16Array([0x3231, 0x3433]);
  assert.strictEqual(
    zlib.crc64nvme(words),
    zlib.crc64nvme(new Uint8Array(words.buffer)));
}

const data = Buffer.allocUnsafe(1 << 20);
for (let i = 0; i < data.length; i++) data[i] = (i * 1103515245 + 12345) >> 16;

// Every length up to a few hundred bytes, at different alignments and with
// different starting values, which covers all the code paths of the
// implementation.
for (let len = 0; len <= 600; len++) {
  const offset = len % 7;
  const chunk = data.subarray(offset, offset + len);
  assert.strictEqual(zlib.crc64nvme(chunk), reference(chunk), `len=${len}`);
  const value = BigInt(len) * 0x9e3779b97f4a7c15n & 0xffffffffffffffffn;
  assert.strictEqual(zlib.crc64nvme(chunk, value), reference(chunk, value),
                     `len=${len} value=${value}`);
}

// Chaining with `value` matches a single pass, across sizes and split points.
{
  assert.strictEqual(zlib.crc64nvme(data.subarray(0, 65537)),
                     reference(data.subarray(0, 65537)));
  for (const len of [1, 7, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 129,
                     239, 240, 241, 255, 256, 257, 4095, 4096, 65537,
                     data.length]) {
    const chunk = data.subarray(0, len);
    const whole = zlib.crc64nvme(chunk);
    for (const split of new Set([0, 1, len >> 1, len - 1, len])) {
      const crc = zlib.crc64nvme(chunk.subarray(split),
                                 zlib.crc64nvme(chunk.subarray(0, split)));
      assert.strictEqual(crc, whole, `len=${len} split=${split}`);
    }
  }
}

// Invalid arguments.
for (const invalid of [undefined, null, true, 1, 1n, () => {}, {}, [],
                       Symbol('s'), new ArrayBuffer(8)]) {
  assert.throws(() => zlib.crc64nvme(invalid), {
    code: 'ERR_INVALID_ARG_TYPE',
    name: 'TypeError',
  });
}

for (const invalid of [null, true, 0, 1, -0, 1.5, '0', () => {}, {}, [],
                       Symbol('s')]) {
  assert.throws(() => zlib.crc64nvme('data', invalid), {
    code: 'ERR_INVALID_ARG_TYPE',
    name: 'TypeError',
    message: /The "value" argument must be of type bigint/,
  });
}

for (const invalid of [-1n, 2n ** 64n, 2n ** 64n + 1n, -(2n ** 64n),
                       2n ** 128n]) {
  assert.throws(() => zlib.crc64nvme('data', invalid), {
    code: 'ERR_OUT_OF_RANGE',
    name: 'RangeError',
    message: /The value of "value" is out of range/,
  });
  assert.throws(() => zlib.crc64nvme(Buffer.from('data'), invalid), {
    code: 'ERR_OUT_OF_RANGE',
    name: 'RangeError',
  });
}

// `undefined` selects the default starting value.
assert.strictEqual(zlib.crc64nvme('123456789', undefined), kCheck);

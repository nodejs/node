// Flags: --experimental-random --expose-internals --js-immutable-arraybuffer
'use strict';

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { gzipSync } = require('node:zlib');
const { internalBinding } = require('internal/test/binding');
const { SeededRandom } = require('node:util/random');

test('fills all kinds of buffers', () => {
  const expected = new SeededRandom(1).bytes(new Uint8Array(100));
  for (const buffer of [
    Buffer.alloc(100),
    new ArrayBuffer(100),
    new SharedArrayBuffer(100),
    new DataView(new ArrayBuffer(100)),
    new Float32Array(25),
    new BigUint64Array(12),
  ]) {
    assert.strictEqual(new SeededRandom(1).bytes(buffer), buffer);
    const bytes = ArrayBuffer.isView(buffer) ?
      new Uint8Array(buffer.buffer, buffer.byteOffset, buffer.byteLength) :
      new Uint8Array(buffer);
    assert.deepStrictEqual(Buffer.from(bytes),
                           Buffer.from(expected.subarray(0, bytes.length)));
  }
  const random = new SeededRandom(1);
  random.bytes(new Uint8Array(0));
  random.bytes(new ArrayBuffer(0));
});

test('does not write outside of the view', () => {
  for (const length of [1, 63, 64, 65, 255, 256, 257, 1000]) {
    for (const compressibility of [0, 0.5, 1]) {
      const all = new Uint8Array(length + 6).fill(7);
      new SeededRandom(1).bytes(all.subarray(3, length + 3), { compressibility });
      assert.deepStrictEqual([...all.subarray(0, 3), ...all.subarray(-3)],
                             [7, 7, 7, 7, 7, 7]);
    }
  }
});

test('depends on the seed and the previous calls', () => {
  const a = new SeededRandom('a');
  const b = new SeededRandom('a');
  const first = a.bytes(Buffer.alloc(1000));
  assert.deepStrictEqual(b.bytes(Buffer.alloc(1000)), first);
  const second = a.bytes(Buffer.alloc(1000));
  assert.notDeepStrictEqual(second, first);
  assert.notDeepStrictEqual(new SeededRandom('b').bytes(Buffer.alloc(1000)), first);

  const state = b.getState();
  assert.deepStrictEqual(b.bytes(Buffer.alloc(1000)), second);
  b.setState(state);
  assert.deepStrictEqual(b.bytes(Buffer.alloc(1000)), second);

  // Samplers are not affected.
  assert.strictEqual(a.normal().sample(), new SeededRandom('a').normal().sample());
});

test('the bytes are evenly distributed', () => {
  const n = 1 << 24;
  const counts = new Float64Array(256);
  for (const byte of new SeededRandom(1).bytes(new Uint8Array(n))) counts[byte]++;
  const expected = n / 256;
  let chi = 0;
  for (const count of counts) chi += (count - expected) ** 2 / expected;
  // The mean is 255 and the standard deviation is 22.6.
  assert.ok(chi > 150 && chi < 370, `${chi}`);
});

test('compressibility', () => {
  const random = new SeededRandom(1);
  for (const length of [2000, 100_000]) {
    for (const compressibility of [0, 0.25, 0.5, 0.75, 1]) {
      const data = random.bytes(Buffer.alloc(length), { compressibility });
      const saved = 1 - gzipSync(data).length / length;
      assert.ok(Math.abs(saved - compressibility) < 0.05,
                `${saved} instead of ${compressibility}`);
    }
  }
  assert.deepStrictEqual(
    random.bytes(Buffer.alloc(300, 1), { compressibility: 1 }),
    Buffer.alloc(300));
});

test('every instruction set generates the same bytes', () => {
  const { fillBytes, kIsa } = internalBinding('random');
  for (const length of [5, 64, 1000]) {
    const expected = new Uint8Array(length);
    fillBytes(expected, 1, 2, 0, 0);
    for (let isa = 1; isa <= kIsa; isa++) {
      const actual = new Uint8Array(length);
      fillBytes(actual, 1, 2, 0, isa);
      assert.deepStrictEqual(actual, expected);
    }
  }
});

test('custom sources', () => {
  const create = () => {
    const other = new SeededRandom(5);
    return new SeededRandom({ source: () => other.random() });
  };
  assert.deepStrictEqual(create().bytes(Buffer.alloc(100)),
                         create().bytes(Buffer.alloc(100)));
});

test('invalid arguments', () => {
  const random = new SeededRandom(1);
  for (const buffer of [undefined, null, 10, 'a', [], {}]) {
    assert.throws(() => random.bytes(buffer), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  const buffer = Buffer.alloc(1);
  assert.throws(() => random.bytes(buffer, 1), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => random.bytes(buffer, { compressibility: '1' }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  for (const compressibility of [-0.1, 1.1, NaN]) {
    assert.throws(() => random.bytes(buffer, { compressibility }),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
  const immutable = new ArrayBuffer(100).transferToImmutable();
  for (const buffer of [immutable, new Uint8Array(immutable)]) {
    assert.throws(() => random.bytes(buffer), {
      code: 'ERR_INVALID_ARG_VALUE',
      message: /must not be backed by an immutable ArrayBuffer/,
    });
  }
  assert.ok(new Uint8Array(immutable).every((byte) => byte === 0));
});

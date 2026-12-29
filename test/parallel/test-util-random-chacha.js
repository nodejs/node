// Flags: --experimental-random --expose-internals
'use strict';

// The values have to be those of the ChaCha12 stream cipher.

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { crc32 } = require('node:zlib');
const { internalBinding } = require('internal/test/binding');
const { SeededRandom } = require('node:util/random');

const { fillWithIsa, init, kIsa, kStateSize, kUniform } =
  internalBinding('random');

// The upper 53 bits of each 64-bit word of the key stream.
function generate(isa, seed, stream, counter, ...counts) {
  const state = new Uint8Array(kStateSize);
  init(state, kUniform, seed, stream, 0, 1, 0);
  new BigUint64Array(state.buffer)[5] = counter;
  return counts.flatMap((count) => {
    const values = new Float64Array(count);
    fillWithIsa(state, undefined, values, 0, count, isa);
    return Array.from(values, (value) => BigInt(value * 2 ** 53));
  });
}

function toWords(hex) {
  const bytes = Buffer.from(hex, 'hex');
  return Array.from({ length: bytes.length / 8 },
                    (_, i) => bytes.readBigUInt64LE(8 * i) >> 11n);
}

for (let isa = 0; isa <= kIsa; isa++) {
  test(`known values, instruction set ${isa}`, () => {
    // Test vector TC1 of draft-strombergson-chacha-test-vectors-01, for keys of
    // 256 bits and 12 rounds.
    assert.deepStrictEqual(generate(isa, 0n, 0, 0n, 16), toWords(
      '9bf49a6a0755f953811fce125f2683d50429c3bb49e074147e0089a52eae155f' +
      '0564f879d27ae3c02ce82834acfa8c793a629f2ca0de6919610be82f411326be' +
      '0bd58841203e74fe86fc71338ce0173dc628ebb719bdcbcc151585214cc089b4' +
      '42258dcda14cf111c602b8971b8cc843e91e46ca905151c02744a6b017e69316'));

    // The rest was generated with another implementation. Uses all bits of the
    // seed and the stream, and the lower half of the counter overflows.
    const words = generate(
      isa, 0x0123456789abcdefn, 2 ** 40 + 9, 2n ** 32n - 17n, 16, 48, 16, 240);
    assert.strictEqual(crc32(words.join()), 1314602651);
  });
}

test('the first stream belongs to random.random()', () => {
  const random = new SeededRandom(1);
  assert.deepStrictEqual(Array.from({ length: 4 }, () => random.random()), [
    0.1505761262046117, 0.5142795388793544,
    0.5112999182860163, 0.2943395481803568,
  ]);
});

test('values have 53 random bits', () => {
  const values = new SeededRandom(1).uniform().fill(new Float64Array(1000));
  assert.ok(values.every((value) => Number.isInteger(value * 2 ** 53)));
  const odd = values.filter((value) => (value * 2 ** 53) % 2 === 1).length;
  assert.ok(odd > 400 && odd < 600, `${odd} of 1000`);
});

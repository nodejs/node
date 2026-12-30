// Flags: --expose-internals --no-warnings
'use strict';

// The structures hash keys with buffer.sipHash13(). The hashes are part of the
// serialized format of filters and sketches, so they must never change, and
// they must be the same as those of the @nodejs/collections package.

require('../common');
const assert = require('node:assert');
const { sipHash13 } = require('node:buffer');
const { existsSync } = require('node:fs');
const path = require('node:path');
const {
  createKeys,
  hashKey,
  hashes,
  sipHash,
} = require('internal/deps/collections/lib/internal/hash');

function toBigInt([low, high]) {
  return (BigInt(high >>> 0) << 32n) | BigInt(low >>> 0);
}

// The fallback for versions without buffer.sipHash13() is not vendored.
assert.ok(!existsSync(path.resolve(
  __dirname, '../../deps/collections/lib/internal/siphash.js')));

{
  const key = Uint8Array.from({ length: 16 }, (_, i) => i);
  for (const input of ['', 'a', '\u20ac\ud800', new Uint8Array(20)]) {
    sipHash(input, key);
    assert.strictEqual(toBigInt(hashes), sipHash13(input, key));
  }
}

for (const [key, expected] of [
  ['', 0x6c0504d9f659b463n],
  ['a', 0xbd4172ab4d6cfd19n],
  ['na\u00efve \u20ac \u{1f600}', 0xee00ecb1e21417c9n],
  ['\ud800', 0x1780ae04f33ee5d7n],
  [0, 0xebf9456daf235a5en],
  [1, 0x0fd514ebd838b794n],
  [-1.5, 0x7ce30effaa74b0f7n],
  [NaN, 0x11f1fcb24b55c9a3n],
  [1n, 0xc9d23fa1961abe24n],
  [-1n, 0x88310110b7ca5e05n],
  [2n ** 63n, 0x8a909dabf878492en],
  [-(2n ** 100n), 0x9098892a4a54a7e6n],
  [new Uint8Array([1]), 0xec15cd5e2c41b83fn],
  [new Uint8Array(9), 0x0f99cc0b419c63f9n],
]) {
  hashKey(key, createKeys({ seed: 0x89abcdef }));
  assert.strictEqual(toBigInt(hashes), expected);
}

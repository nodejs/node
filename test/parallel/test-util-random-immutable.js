// Flags: --experimental-random --js-immutable-arraybuffer
'use strict';

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { SeededRandom } = require('node:util/random');

// 8 is copied from the internal buffer, 64 and 1024 are filled natively, and
// 200 is a mix of both.
for (const length of [1, 8, 64, 200, 1024]) {
  for (const buffered of [false, true]) {
    test(`fill() ${length} immutable values, buffered: ${buffered}`, () => {
      const immutable = new Float64Array(
        new Float64Array(length + 2).buffer.transferToImmutable());
      const sampler = new SeededRandom(1).normal();
      const reference = new SeededRandom(1).normal();
      if (buffered) {
        assert.strictEqual(sampler.sample(), reference.sample());
      }
      for (const array of [immutable, immutable.subarray(1, length + 1)]) {
        assert.throws(() => sampler.fill(array), {
          code: 'ERR_INVALID_ARG_VALUE',
          name: 'TypeError',
          message: /must not be backed by an immutable ArrayBuffer/,
        });
      }
      assert.ok(immutable.every((value) => value === 0));

      // The failed calls did not consume any values.
      assert.deepStrictEqual(sampler.fill(new Float64Array(300)),
                             reference.fill(new Float64Array(300)));
    });
  }
}

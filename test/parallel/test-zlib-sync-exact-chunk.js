'use strict';
// A full scratch buffer still needs another write to check for more output.
// The result must stay independent of the scratch buffer used on later calls.

require('../common');
const assert = require('assert');
const { constants, deflateSync, inflateSync } = require('zlib');

const size = constants.Z_DEFAULT_CHUNK;
const input = Buffer.alloc(size, 'a');
const compressed = deflateSync(input);
const larger = Buffer.alloc(size + 1, 'b');
const overflow = deflateSync(larger);

for (const opts of [undefined, { maxOutputLength: size }]) {
  const result = inflateSync(compressed, opts);
  assert.throws(() => inflateSync(compressed.subarray(0, -1), opts),
                { code: 'Z_BUF_ERROR' });
  if (opts === undefined) {
    assert.deepStrictEqual(inflateSync(overflow), larger);
  } else {
    assert.throws(() => inflateSync(overflow, opts),
                  { code: 'ERR_BUFFER_TOO_LARGE' });
  }
  assert.deepStrictEqual(result, input);
}

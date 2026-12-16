'use strict';

const common = require('../common');
const fixtures = require('../common/fixtures');
const assert = require('assert');
const fs = require('fs');

// Lengths >= 2 ** 32 used to wrap through `length |= 0` before validation:
// 2 ** 32 became 0 (read 0 bytes) and 2 ** 32 + 10 became 10.
// See https://github.com/nodejs/node/issues/68311

const filepath = fixtures.path('x.txt');
const fd = fs.openSync(filepath, 'r');
const buffer = Buffer.alloc(64);

const expected = {
  code: 'ERR_OUT_OF_RANGE',
  name: 'RangeError',
};

for (const length of [2 ** 31, 2 ** 32, 2 ** 32 + 10]) {
  assert.throws(() => fs.readSync(fd, buffer, 0, length, 0), expected);
  assert.throws(
    () => fs.read(fd, buffer, 0, length, 0, common.mustNotCall()),
    expected,
  );
}

(async () => {
  const filehandle = await fs.promises.open(filepath, 'r');
  try {
    for (const length of [2 ** 31, 2 ** 32, 2 ** 32 + 10]) {
      await assert.rejects(
        filehandle.read(buffer, 0, length, 0),
        expected,
      );
    }
  } finally {
    await filehandle.close();
    fs.closeSync(fd);
  }
})().then(common.mustCall());

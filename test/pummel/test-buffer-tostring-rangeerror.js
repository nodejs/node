'use strict';

const common = require('../common');

// This test ensures that Node.js throws an Error when trying to convert a
// large buffer into a string.
// Regression test for https://github.com/nodejs/node/issues/649.

if (!common.enoughTestMem) {
  common.skip('skipped due to memory requirements');
}

const assert = require('assert');
const {
  Buffer,
  constants: {
    MAX_STRING_LENGTH,
  },
} = require('buffer');

const len = MAX_STRING_LENGTH + 1;
const message = {
  code: 'ERR_STRING_TOO_LONG',
  name: 'Error',
};

function test(getBuffer) {
  let buf;
  try {
    buf = getBuffer();
  } catch (e) {
    // If the buffer allocation fails, we skip the test.
    if (e.code === 'ERR_MEMORY_ALLOCATION_FAILED' || /Array buffer allocation failed/.test(e.message)) {
      return;
    }
  }
  // MAX_STRING_LENGTH counts UTF-16 units, not bytes. Uninitialized memory can
  // hold multi-byte UTF-8 sequences, which decode to fewer units than they
  // occupy bytes, and a single one of them is enough to bring the result down
  // to MAX_STRING_LENGTH or less. ASCII bytes keep the decoded length equal to
  // the buffer length.
  buf.fill(0);
  assert.throws(() => { buf.toString('utf8'); }, message);
  // Free the memory now, so that only one of the large buffers exists at a time.
  buf.buffer.transfer(0);
}

test(() => Buffer(len));
test(() => Buffer.alloc(len));
test(() => Buffer.allocUnsafe(len));
test(() => Buffer.allocUnsafeSlow(len));

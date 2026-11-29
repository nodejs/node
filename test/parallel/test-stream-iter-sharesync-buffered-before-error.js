// Flags: --experimental-stream-iter
'use strict';

// A SyncShare consumer reads the data buffered for it before it throws the
// source's error, as the consumers of an async share do.

require('../common');
const assert = require('assert');
const { shareSync } = require('stream/iter');

const decoder = new TextDecoder();
const error = new Error('source failed');
function* source() {
  yield 'a';
  yield 'b';
  throw error;
}

function read(it) {
  const log = [];
  for (;;) {
    let result;
    try {
      result = it.next();
    } catch (e) {
      assert.strictEqual(e, error);
      log.push('error');
      return log;
    }
    if (result.done) return log;
    log.push(decoder.decode(result.value[0]));
  }
}

const sh = shareSync(source());
const first = sh.pull()[Symbol.iterator]();
const second = sh.pull()[Symbol.iterator]();
assert.deepStrictEqual(read(first), ['a', 'b', 'error']);
assert.deepStrictEqual(read(second), ['a', 'b', 'error']);
assert.strictEqual(sh.consumerCount, 0);
assert.throws(() => second.next(), error);

// With transforms too.
const sh2 = shareSync(source());
const plain = sh2.pull()[Symbol.iterator]();
const transformed = sh2.pull((chunks) => chunks)[Symbol.iterator]();
assert.deepStrictEqual(read(plain), ['a', 'b', 'error']);
assert.deepStrictEqual(read(transformed), ['a', 'b', 'error']);

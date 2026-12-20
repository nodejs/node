'use strict';

const common = require('../common');
const assert = require('node:assert');
const { Duplex } = require('node:stream');
const { finished } = require('node:stream/promises');

// Promise resolution looks up `then` synchronously. Limit the check to
// the stream operation so it does not affect the async iterator's results.
function checkThen(fn) {
  let reads = 0;
  Object.defineProperty(Object.prototype, 'then', {
    configurable: true,
    get() {
      reads++;
      return undefined;
    },
  });
  try {
    fn();
  } finally {
    delete Object.prototype.then;
  }
  assert.strictEqual(reads, 0);
}

async function* identity(source) {
  for await (const chunk of source) {
    yield chunk;
  }
}

async function test() {
  const duplex = Duplex.from(identity);
  const output = duplex.toArray();
  const done = finished(duplex);
  await new Promise((resolve) => {
    checkThen(() => duplex.write(42, resolve));
  });
  checkThen(() => duplex.end());
  await done;
  assert.deepStrictEqual(await output, [42]);

  const pending = Duplex.from(identity);
  const closed = finished(pending);
  pending.resume();
  await new Promise((resolve) => setImmediate(resolve));
  const error = new Error('stopped');
  checkThen(() => pending.destroy(error));
  await assert.rejects(closed, error);
}

test().then(common.mustCall());

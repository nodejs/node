// Flags: --expose-internals
'use strict';

require('../common');
const assert = require('assert');
const { MessageQueue } = require('internal/http/message_queue');

function check(queue, expected) {
  assert.strictEqual(queue.length, expected.length);
  assert.strictEqual(queue.first, expected[0]);
  assert.strictEqual(queue.last, expected[expected.length - 1]);
}

{
  const queue = new MessageQueue();
  check(queue, []);
  assert.strictEqual(queue.shift(), undefined);
  check(queue, []);

  // There is no array as long as there is at most one entry.
  for (let i = 0; i < 3; i++) {
    const message = { i };
    queue.push(message);
    check(queue, [message]);
    assert.strictEqual(queue.rest, undefined);
    assert.strictEqual(queue.shift(), message);
    check(queue, []);
  }
}

// Compare with an array, for various ratios of additions and removals.
for (const [pushes, shifts] of [[1, 1], [3, 2], [300, 299], [1000, 1], [7, 500]]) {
  const queue = new MessageQueue();
  const expected = [];
  let id = 0;

  for (let round = 0; round < 20; round++) {
    for (let i = 0; i < pushes; i++) {
      const message = { id: id++ };
      queue.push(message);
      expected.push(message);
      check(queue, expected);
    }
    for (let i = 0; i < shifts; i++) {
      assert.strictEqual(queue.shift(), expected.shift());
      check(queue, expected);
    }
  }

  while (expected.length > 0) {
    assert.strictEqual(queue.shift(), expected.shift());
    check(queue, expected);
  }
  assert.strictEqual(queue.rest, undefined);
}

// Removed entries are not retained, and a queue that never becomes empty does
// not grow.
{
  const queue = new MessageQueue();
  for (let i = 0; i < 10; i++) queue.push({ i });
  for (let i = 10; i < 10_000; i++) {
    queue.push({ i });
    const removed = queue.shift();
    assert.strictEqual(removed.i, i - 10);
    assert(!queue.rest.includes(removed));
    assert(queue.rest.length < 200);
  }
}

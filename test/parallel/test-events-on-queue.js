'use strict';

const common = require('../common');
const assert = require('assert');
const { EventEmitter, on } = require('events');

async function testQueueReuse() {
  const ee = new EventEmitter();
  const iterator = on(ee, 'data');

  // Fill and drain 64 slots so the first block wraps with bottom === 64.
  for (let i = 0; i < 64; i++) ee.emit('data', i);
  for (let i = 0; i < 64; i++) {
    assert.deepStrictEqual(await iterator.next(), { value: [i], done: false });
  }

  // Drain part of a burst, then refill across block boundaries.
  const count = 512;
  for (let i = 0; i < count; i++) ee.emit('data', i);
  for (let i = 0; i < count / 2; i++) {
    assert.deepStrictEqual(await iterator.next(), { value: [i], done: false });
  }
  for (let i = count; i < count * 2; i++) ee.emit('data', i);
  for (let i = count / 2; i < count * 2; i++) {
    assert.deepStrictEqual(await iterator.next(), { value: [i], done: false });
  }

  // Reuse blocks from the event queue for pending reads.
  const pending = Array.from({ length: count }, () => iterator.next());
  for (let i = 0; i < count / 2; i++) ee.emit('data', i);
  await iterator.return();
  const results = await Promise.all(pending);
  for (let i = 0; i < count; i++) {
    assert.deepStrictEqual(results[i], i < count / 2 ?
      { value: [i], done: false } : { value: undefined, done: true });
  }
  assert.strictEqual(ee.listenerCount('data'), 0);
  assert.strictEqual(ee.listenerCount('error'), 0);
}

async function testPoolRecyclingLimit() {
  const ee = new EventEmitter();
  const iterator = on(ee, 'data');
  // Each 128-slot block holds 127 items; 1,026 blocks exceed the 1,024 cap.
  const count = 127 * 1026 + 3;

  for (let i = 0; i < count; i++) ee.emit('data', i);
  for (let i = 0; i < count; i++) {
    const result = await iterator.next();
    assert.strictEqual(result.done, false);
    assert.strictEqual(result.value.length, 1);
    assert.strictEqual(result.value[0], i);
  }
  await iterator.return();
  assert.strictEqual(ee.listenerCount('data'), 0);
  assert.strictEqual(ee.listenerCount('error'), 0);
  assert.deepStrictEqual(await iterator.next(), {
    value: undefined,
    done: true,
  });

  // Pooled blocks still work after hitting the block cap.
  const afterCap = on(ee, 'data');
  for (let i = 0; i < 200; i++) ee.emit('data', i);
  for (let i = 0; i < 200; i++) {
    assert.deepStrictEqual(await afterCap.next(), {
      value: [i],
      done: false,
    });
  }

  const pending = Array.from({ length: 200 }, () => afterCap.next());
  const boom = new Error('boom');
  ee.emit('error', boom);
  await assert.rejects(pending[0], boom);
  const results = await Promise.all(pending.slice(1));
  for (const result of results) {
    assert.deepStrictEqual(result, { value: undefined, done: true });
  }
  assert.strictEqual(ee.listenerCount('data'), 0);
  assert.strictEqual(ee.listenerCount('error'), 0);
}

async function testHighWaterMark() {
  const ee = new EventEmitter();
  ee.pause = common.mustCall();
  ee.resume = common.mustCall();
  const iterator = on(ee, 'data', { highWaterMark: 1024 });
  const count = 2500;

  for (let i = 0; i < count; i++) ee.emit('data', i);
  for (let i = 0; i < count; i++) {
    assert.deepStrictEqual(await iterator.next(), {
      value: [i],
      done: false,
    });
  }
  await iterator.return();
  assert.strictEqual(ee.listenerCount('data'), 0);
  assert.strictEqual(ee.listenerCount('error'), 0);

  // 127 is the last value that selects the small queue.
  const ee127 = new EventEmitter();
  ee127.pause = common.mustCall();
  ee127.resume = common.mustCall();
  const iter127 = on(ee127, 'data', { highWaterMark: 127 });

  for (let i = 0; i < 200; i++) ee127.emit('data', i);
  for (let i = 0; i < 200; i++) {
    assert.deepStrictEqual(await iter127.next(), {
      value: [i],
      done: false,
    });
  }
  await iter127.return();
  assert.strictEqual(ee127.listenerCount('data'), 0);
  assert.strictEqual(ee127.listenerCount('error'), 0);

  // 128 selects the fixed queue; the legacy lowercase option is accepted.
  const ee128 = new EventEmitter();
  ee128.pause = common.mustCall();
  ee128.resume = common.mustCall();
  const iter128 = on(ee128, 'data', { highWatermark: 128 });

  for (let i = 0; i < 200; i++) ee128.emit('data', i);
  for (let i = 0; i < 200; i++) {
    assert.deepStrictEqual(await iter128.next(), {
      value: [i],
      done: false,
    });
  }
  await iter128.return();
  assert.strictEqual(ee128.listenerCount('data'), 0);
  assert.strictEqual(ee128.listenerCount('error'), 0);
}

async function test() {
  await testQueueReuse();
  await testPoolRecyclingLimit();
  await testHighWaterMark();
}

test().then(common.mustCall());

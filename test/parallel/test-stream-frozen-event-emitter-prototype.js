'use strict';

// Streams must remain usable after freezing EventEmitter.prototype.
const common = require('../common');
const assert = require('assert');
const { EventEmitter } = require('events');
const { Duplex, Readable, Transform, Writable } = require('stream');
const { text } = require('stream/consumers');
const { pipeline } = require('stream/promises');
const { spawnSyncAndAssert } = require('../common/child_process');

if (process.argv[2] !== 'child') {
  spawnSyncAndAssert(process.execPath, [...process.execArgv, __filename, 'child'], {
    stdout: '',
    stderr: '',
  });
} else {
  process.stdout.write('');
  process.stderr.write('');
  test().then(common.mustCall());
}

async function test() {
  testInitialization();
  assert.strictEqual(await text(Readable.from(['before freeze OK'])), 'before freeze OK');
  Object.freeze(EventEmitter.prototype);
  assert.strictEqual(await text(Readable.from(['after freeze OK'])), 'after freeze OK');
  testInitialization();

  const chunks = [];
  const writable = new Writable({
    write: common.mustCall((chunk, encoding, callback) => {
      chunks.push(chunk.toString());
      callback();
    }),
  });
  await pipeline(Readable.from(['written']), writable);
  assert.deepStrictEqual(chunks, ['written']);

  const duplex = new Duplex({
    read: common.mustCall(function() {
      this.push('read');
      this.push(null);
    }),
    write: common.mustCall((chunk, encoding, callback) => {
      assert.strictEqual(chunk.toString(), 'write');
      callback();
    }),
  });
  duplex.end('write');
  assert.strictEqual(await text(duplex), 'read');

  const transform = new Transform({
    transform: common.mustCall((chunk, encoding, callback) => {
      callback(null, chunk.toString().toUpperCase());
    }),
  });
  const transformed = text(transform);
  await pipeline(Readable.from(['transformed']), transform);
  assert.strictEqual(await transformed, 'TRANSFORMED');
}

function testInitialization() {
  for (const Constructor of [Readable, Writable, Duplex, Transform]) {
    for (const events of [undefined, null, {}]) {
      const stream = { __proto__: Constructor.prototype };
      // Preserve attributes of pre-existing writable instance properties, even
      // when they are nonconfigurable and initially nullish.
      Object.defineProperty(stream, '_events', { value: events, writable: true });
      Constructor.call(stream);
      const initialized = stream._events;
      assert.notStrictEqual(initialized, null);
      assert.notStrictEqual(initialized, undefined);
      if (events !== null && events !== undefined) {
        assert.strictEqual(initialized, events);
      }
      assert.deepStrictEqual(Object.getOwnPropertyDescriptor(stream, '_events'), {
        value: initialized,
        writable: true,
        enumerable: false,
        configurable: false,
      });

      stream.on('retained', common.mustCall());
      Constructor.call(stream);
      assert.strictEqual(stream._events, initialized);
      stream.emit('retained');
      stream.destroy();
    }
  }
}

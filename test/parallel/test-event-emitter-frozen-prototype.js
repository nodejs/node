'use strict';

// Freezing prototype defaults must not prevent mutable EventEmitter instances.
const common = require('../common');
const assert = require('assert');
const { EventEmitter } = require('events');
const { spawnSyncAndAssert } = require('../common/child_process');

if (process.argv[2] !== 'child') {
  for (const captureRejections of ['false', 'true']) {
    spawnSyncAndAssert(process.execPath, [...process.execArgv, __filename, 'child', captureRejections], {
      stdout: '',
      stderr: '',
    });
  }
} else {
  // Initialize diagnostics before freezing the prototype: stdio uses streams.
  process.stdout.write('');
  process.stderr.write('');
  EventEmitter.captureRejections = process.argv[3] === 'true';
  const descriptors = Object.getOwnPropertyDescriptors(new EventEmitter());
  Object.freeze(EventEmitter.prototype);
  assert.deepStrictEqual(Object.getOwnPropertyDescriptors(new EventEmitter()), descriptors);

  const emitter = new EventEmitter();
  const other = new EventEmitter();
  const listener = common.mustCall();
  emitter.on('event', listener);
  assert.strictEqual(emitter.listenerCount('event'), 1);
  assert.strictEqual(other.listenerCount('event'), 0);
  assert.strictEqual(emitter.emit('event'), true);
  emitter.removeListener('event', listener);
  assert.strictEqual(emitter.listenerCount('event'), 0);

  emitter.once('once', common.mustCall());
  emitter.emit('once');
  assert.strictEqual(emitter.emit('once'), false);
  emitter.on('removed', common.mustNotCall());
  emitter.removeAllListeners();
  assert.deepStrictEqual(emitter.eventNames(), []);

  emitter.setMaxListeners(20);
  assert.strictEqual(emitter.getMaxListeners(), 20);
  assert.strictEqual(other.getMaxListeners(), EventEmitter.defaultMaxListeners);

  const capturing = new EventEmitter({ captureRejections: true });
  const error = new Error('captured');
  capturing.on('error', common.mustCall((err) => assert.strictEqual(err, error)));
  capturing.on('reject', common.mustCall(async () => { throw error; }));
  capturing.emit('reject');
  // An explicit false option remains valid with a frozen prototype.
  new EventEmitter({ captureRejections: false });
  assert.throws(() => new EventEmitter({ captureRejections: 'yes' }), {
    code: 'ERR_INVALID_ARG_TYPE',
  });

  // An inherited initialized table must still be isolated for each instance.
  function Subclass() {
    EventEmitter.call(this);
  }
  Subclass.prototype = new EventEmitter();
  Subclass.prototype.setMaxListeners(25);
  const first = new Subclass();
  const second = new Subclass();
  first.on('isolated', common.mustNotCall());
  assert.strictEqual(second.emit('isolated'), false);
  assert.strictEqual(Subclass.prototype.emit('isolated'), false);
  assert.strictEqual(first.getMaxListeners(), 25);

  // Reinitialization must preserve an existing instance's listeners and limit.
  emitter.on('retained', common.mustCall());
  EventEmitter.call(emitter);
  assert.strictEqual(emitter.getMaxListeners(), 20);
  emitter.emit('retained');
}

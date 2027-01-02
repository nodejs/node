'use strict';

// Event tables must be initialized as own state even when only the inherited
// default is read-only and the rest of the prototype remains mutable.
const common = require('../common');
const assert = require('assert');
const { EventEmitter } = require('events');
const { Duplex, Readable, Transform, Writable } = require('stream');
const { spawnSyncAndAssert } = require('../common/child_process');

if (process.argv[2] !== 'child') {
  spawnSyncAndAssert(process.execPath, [...process.execArgv, __filename, 'child'], {
    stdout: '',
    stderr: '',
  });
} else {
  process.stdout.write('');
  process.stderr.write('');
  Object.defineProperty(EventEmitter.prototype, '_events', { writable: false });
  assert.strictEqual(Object.isFrozen(EventEmitter.prototype), false);

  for (const Constructor of [Readable, Writable, Duplex, Transform]) {
    const stream = new Constructor();
    stream.on('event', common.mustCall((value) => assert.strictEqual(value, 42)));
    stream.emit('event', 42);
    stream.removeAllListeners();
    assert.deepStrictEqual(stream.eventNames(), []);
    stream.destroy();
  }
}

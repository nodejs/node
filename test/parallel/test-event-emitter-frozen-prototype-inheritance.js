'use strict';

// Own state initialization must preserve inherited listener limits and isolate
// instances whose prototype already contains frozen EventEmitter state.
const common = require('../common');
const assert = require('assert');
const { EventEmitter } = require('events');
const { spawnSyncAndAssert } = require('../common/child_process');

if (process.argv[2] !== 'child') {
  for (const scenario of ['limit', 'subclass']) {
    spawnSyncAndAssert(process.execPath, [...process.execArgv, __filename, 'child', scenario], {
      stdout: '',
      stderr: '',
    });
  }
} else {
  process.stdout.write('');
  process.stderr.write('');

  function Subclass() {
    EventEmitter.call(this);
  }
  Subclass.prototype = new EventEmitter();
  Subclass.prototype.setMaxListeners(25);

  if (process.argv[3] === 'limit') {
    Object.freeze(EventEmitter.prototype);
    const first = new Subclass();
    const second = new Subclass();
    assert.strictEqual(first.getMaxListeners(), 25);
    Subclass.prototype.setMaxListeners(30);
    assert.strictEqual(first.getMaxListeners(), 30);
    assert.strictEqual(second.getMaxListeners(), 30);

    first.setMaxListeners(40);
    Subclass.prototype.setMaxListeners(50);
    assert.strictEqual(first.getMaxListeners(), 40);
    assert.strictEqual(second.getMaxListeners(), 50);
  } else {
    Object.freeze(Subclass.prototype);
    const first = new Subclass();
    const second = new Subclass();
    first.on('event', common.mustCall());
    assert.strictEqual(second.listenerCount('event'), 0);
    assert.strictEqual(Subclass.prototype.listenerCount('event'), 0);
    first.emit('event');
    first.setMaxListeners(30);
    assert.strictEqual(first.getMaxListeners(), 30);
    assert.strictEqual(second.getMaxListeners(), 25);
  }
}

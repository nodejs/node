'use strict';
const assert = require('node:assert');
const { after, afterEach, before, beforeEach, describe, it } = require('node:test');
const { log } = require('./log.js');

describe('hooks', () => {
  const contexts = new Set();
  const signals = new Set();
  let shared = 0;

  before(() => log('before'));
  after(() => log('after'));
  beforeEach(() => log('beforeEach'));
  afterEach(() => log('afterEach'));

  it('state', { repeat: 3 }, (t) => {
    shared++;
    contexts.add(t);
    signals.add(t.signal);
    const fn = t.mock.fn();
    fn();
    assert.strictEqual(fn.mock.callCount(), 1);
    t.after(() => log('own-after'));
    log('body');
  });

  it('callback', { repeat: 2 }, (t, done) => {
    log('callback');
    setImmediate(done);
  });

  after(() => {
    assert.strictEqual(shared, 3);
    assert.strictEqual(contexts.size, 3);
    assert.strictEqual(signals.size, 3);
    for (const signal of signals) {
      assert.strictEqual(signal.aborted, true);
    }
  });
});

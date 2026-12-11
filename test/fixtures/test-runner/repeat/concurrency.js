'use strict';
const assert = require('node:assert');
const { after, describe, it } = require('node:test');
const { log } = require('./log.js');

function tracker(name, expected) {
  let active = 0;
  let max = 0;
  const run = async () => {
    active++;
    max = Math.max(max, active);
    await new Promise(setImmediate);
    await new Promise(setImmediate);
    active--;
  };
  after(() => {
    log(`${name}:${max}`);
    assert.strictEqual(max, expected);
  });
  return run;
}

for (const [name, concurrency, expected] of [['c1', 1, 1], ['c2', 2, 2], ['ctrue', true, 4]]) {
  describe(name, { concurrency }, () => {
    const run = tracker(name, expected);
    it('repeated', { repeat: 3 }, run);
    it('sibling', run);
  });
}

describe('scale', { concurrency: 4 }, () => {
  const run = tracker('scale', 4);
  it('noop', { repeat: 1000 }, run);
});

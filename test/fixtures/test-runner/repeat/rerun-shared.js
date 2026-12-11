'use strict';
const { test } = require('node:test');
const { log } = require('./log.js');

// Both parents declare their child from this one source location.
function child(t, name) {
  return t.test(name, () => {
    log(name);
    if (process.env.FAIL_CHILD === name) {
      throw new Error(`${name} failed`);
    }
  });
}

test('first', { repeat: Number(process.env.FIRST_REPEAT ?? 1) }, async (t) => {
  await child(t, 'first child');
  if (process.env.FAIL_FIRST_ONCE === '1' && t.attempt === 0) {
    throw new Error('first failed on the first attempt');
  }
});

test('second', async (t) => {
  await child(t, 'second child');
});

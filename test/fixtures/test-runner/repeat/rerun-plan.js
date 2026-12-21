'use strict';
const { test } = require('node:test');
const { log } = require('./log.js');

test('planned parent', async (t) => {
  t.plan(2 + Number(process.env.CHILD_REPEAT));
  t.assert.ok(true);
  await t.test('child', { repeat: Number(process.env.CHILD_REPEAT) }, () => log('child'));
  await t.test('sibling', () => {
    if (t.attempt === 0) {
      throw new Error('sibling failed on first attempt');
    }
  });
});

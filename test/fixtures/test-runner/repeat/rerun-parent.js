'use strict';
const { test } = require('node:test');
const { log } = require('./log.js');

test('parent', async (t) => {
  log('parent');
  await t.test('child', () => log('child'));
  if (t.attempt === 0) {
    throw new Error('parent failed on first attempt');
  }
});

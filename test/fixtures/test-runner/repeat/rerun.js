'use strict';
const { describe, test } = require('node:test');
const { log } = require('./log.js');

const failOnce = process.env.FAIL_ONCE === '1';
let groupRuns = 0;

test('group', async (t) => {
  log('group');
  await t.test('descendant', () => log('descendant'));
  if (failOnce && t.attempt === 0 && ++groupRuns === 2) {
    throw new Error('second execution failed');
  }
});

test('passing group', { repeat: 3 }, async (t) => {
  log('passing-group');
  await t.test('skipped child', { skip: 'not now' }, () => {});
  await describe('nested suite', () => {
    test('nested test', () => log('nested-test'));
  });
});

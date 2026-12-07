'use strict';
const assert = require('node:assert');
const { test } = require('node:test');
const { log } = require('./log.js');

let middle = 0;
test('fails middle', { repeat: 3 }, () => {
  log('fails-middle');
  if (++middle === 2) {
    throw new Error('middle failed');
  }
});

test('xfail', { repeat: 2, expectFailure: true }, () => {
  throw new Error('expected');
});

test('todo', { repeat: 2, todo: true }, () => {
  throw new Error('todo');
});

let runtime = 0;
test('runtime skip', { repeat: 3 }, (t) => {
  if (++runtime === 2) {
    t.skip('one execution');
    return;
  }
  log('runtime-skip-body');
});

test.skip('static skip', { repeat: 3 }, () => log('never'));
test('skip reason', { repeat: 2, skip: 'reason' }, () => log('never'));

test('awaiting a failing group does not reject', async (t) => {
  let runs = 0;
  await t.test('failing child', { repeat: 2 }, () => {
    runs++;
    throw new Error('child failed');
  });
  assert.strictEqual(runs, 2);
  log('after-await');
});

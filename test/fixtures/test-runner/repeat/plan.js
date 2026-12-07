'use strict';
const { test } = require('node:test');

test('plan matches', async (t) => {
  t.plan(4);
  t.assert.ok(true);
  await t.test('child', { repeat: 3 }, (ct) => {
    ct.plan(1);
    ct.assert.ok(true);
  });
});

test('plan too small', async (t) => {
  t.plan(2);
  t.assert.ok(true);
  await t.test('child', { repeat: 3 }, () => {});
});

test('captured parent context', async (t) => {
  t.plan(6);
  await t.test('child', { repeat: 3 }, () => {
    t.assert.ok(true);
  });
});

test('skipped children count', async (t) => {
  t.plan(3);
  await t.test('child', { repeat: 3, skip: true }, () => {});
});

// Repetition must match separately declared siblings under plan waiting.
test('plan wait repeated', (t) => {
  t.plan(3, { wait: true });
  setImmediate(() => t.test('late', { repeat: 3 }, () => {}));
});

test('plan wait ordinary', (t) => {
  t.plan(3, { wait: true });
  setImmediate(() => {
    t.test('late', () => {});
    t.test('late', () => {});
    t.test('late', () => {});
  });
});

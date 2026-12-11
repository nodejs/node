'use strict';
const assert = require('node:assert');
const { describe, it, test } = require('node:test');

const invalid = [0, -1, 1.5, 2 ** 32, NaN, Infinity, '2', true, false, null, {}];

test('t.test() and global test() reject invalid counts', (t) => {
  for (const repeat of invalid) {
    assert.throws(() => t.test('x', { repeat }), {
      code: /ERR_INVALID_ARG_TYPE|ERR_OUT_OF_RANGE/,
    }, `repeat ${String(repeat)}`);
    assert.throws(() => test('x', { repeat }), {
      code: /ERR_INVALID_ARG_TYPE|ERR_OUT_OF_RANGE/,
    }, `repeat ${String(repeat)}`);
    assert.throws(() => t.test('x', { repeat, skip: true }), {
      code: /ERR_INVALID_ARG_TYPE|ERR_OUT_OF_RANGE/,
    }, `skipped repeat ${String(repeat)}`);
  }
});

test('a rejected subtest counts toward the plan, as without repeat', (t) => {
  t.plan(2);
  assert.throws(() => t.test('x', { repeat: 0 }), { code: 'ERR_OUT_OF_RANGE' });
  t.assert.ok(true);
});

test('undefined uses the default', async (t) => {
  let runs = 0;
  await t.test('x', { repeat: undefined }, () => runs++);
  assert.strictEqual(runs, 1);
});

describe('wrapper', () => {
  describe('invalid suite option', { repeat: 0 }, () => {
    it('never runs', () => {});
  });
});

describe('suite with invalid child', () => {
  it('invalid', { repeat: -1 }, () => {});
});

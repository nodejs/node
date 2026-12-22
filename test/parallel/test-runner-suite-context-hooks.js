'use strict';
const common = require('../common');
const assert = require('node:assert');
const { describe, it, suite, test } = require('node:test');

const events = [];

describe('SuiteContext hooks and tests', (s) => {
  s.before(common.mustCall((ctx) => {
    assert.strictEqual(ctx.name, 'SuiteContext hooks and tests');
    events.push('before');
  }));

  s.beforeEach(common.mustCall((t) => {
    t.myNamespace = { foo: 'foo' };
    events.push(`beforeEach ${t.name}`);
  }, 4));

  s.afterEach(common.mustCall((t) => {
    assert.deepStrictEqual(t.myNamespace, { foo: 'foo' });
    events.push(`afterEach ${t.name}`);
  }, 4));

  s.after(common.mustCall((ctx) => {
    assert.strictEqual(ctx.name, 'SuiteContext hooks and tests');
    events.push('after');
  }));

  const promise = s.test('first', common.mustCall((t) => {
    assert.strictEqual(t.fullName, 'SuiteContext hooks and tests > first');
    assert.deepStrictEqual(t.myNamespace, { foo: 'foo' });
    events.push('first');
  }));
  assert.ok(promise instanceof Promise);

  // The test does not run until the suite function has returned.
  assert.deepStrictEqual(events, []);

  it('second', common.mustCall((t) => {
    assert.deepStrictEqual(t.myNamespace, { foo: 'foo' });
    events.push('second');
  }));

  s.test('third', { skip: true }, common.mustNotCall());

  s.test('fourth', common.mustCall(async (t) => {
    events.push('fourth');
    await t.test('subtest', common.mustCall(() => {
      events.push('subtest');
    }));
  }));
});

suite('hook options are validated', (s) => {
  assert.throws(() => s.before(() => {}, { timeout: -1 }), {
    code: 'ERR_OUT_OF_RANGE',
  });
});

test('hooks and tests ran in order', () => {
  assert.deepStrictEqual(events, [
    'before',
    'beforeEach first',
    'first',
    'afterEach first',
    'beforeEach second',
    'second',
    'afterEach second',
    'beforeEach fourth',
    'fourth',
    'beforeEach subtest',
    'subtest',
    'afterEach subtest',
    'afterEach fourth',
    'after',
  ]);
});

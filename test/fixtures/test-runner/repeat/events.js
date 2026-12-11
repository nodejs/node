'use strict';
const { describe, it, test } = require('node:test');

describe('outer', () => {
  it('leaf', { repeat: 3 }, (t) => t.log('leaf log'));
  it('single', () => {});
});

test('parent', { repeat: 2 }, async (t) => {
  await t.test('child', () => {});
});

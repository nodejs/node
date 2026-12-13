'use strict';
const { describe, it, test } = require('node:test');

describe('suite', () => {
  it('passes', () => {});

  it('fails', () => {
    throw new Error('failed');
  });

  describe('nested suite', () => {
    it('is skipped', { skip: 'not needed' }, () => {});

    it('is a failing todo', { todo: 'not ready' }, () => {
      throw new Error('failed todo');
    });
  });
});

test('with diagnostic', (t) => {
  t.diagnostic('first line\nsecond line');
});

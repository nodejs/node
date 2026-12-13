'use strict';
const { describe, it, test } = require('node:test');

describe('named-after-file.js', () => {
  it('passes', () => {});
});

test('file.js', () => {});

test('js', () => {
  throw new Error('failed');
});

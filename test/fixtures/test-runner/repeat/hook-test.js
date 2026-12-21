'use strict';
const { beforeEach, describe, it, test } = require('node:test');
const { log } = require('./log.js');

describe('suite', () => {
  beforeEach(() => {
    test('from hook', () => log('from-hook'));
  });
  it('leaf', () => log('leaf'));
});

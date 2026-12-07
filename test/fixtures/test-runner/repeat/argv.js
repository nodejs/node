'use strict';
const { test } = require('node:test');
const { log } = require('./log.js');

test('argv', () => {
  const flags = process.execArgv.filter((arg) => arg.startsWith('--experimental-test-repeat'));
  log(flags.length === 0 ? 'none' : flags.join(','));
});

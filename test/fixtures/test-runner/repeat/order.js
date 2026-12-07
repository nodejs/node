'use strict';
const { test } = require('node:test');
const { log } = require('./log.js');

let execution = 0;
test('a', { repeat: 3 }, () => log(`a${execution++}`));
test('b', { repeat: 3 }, () => log(`b${execution++}`));

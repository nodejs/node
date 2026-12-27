'use strict';
const { test } = require('node:test');

test('first', { tags: ['first', 'shared'] }, () => {});
test('second', { tags: ['second', 'shared'] }, () => {});
test('third', () => {});

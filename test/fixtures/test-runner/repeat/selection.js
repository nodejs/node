'use strict';
const { describe, it, test } = require('node:test');
const { log } = require('./log.js');

describe('selected', () => {
  it('repeated', { repeat: 3 }, () => log('repeated'));
  it('other', { repeat: 3 }, () => log('other'));
});

test('only sibling', { repeat: 2 }, () => log('only-sibling'));
test('only target', { repeat: 2, only: true }, () => log('only-target'));

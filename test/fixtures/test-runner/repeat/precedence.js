'use strict';
const { after, before, describe, it, test } = require('node:test');
const { log } = require('./log.js');

test('root-default', () => log('root-default'));

describe('suite3', { repeat: 3 }, () => {
  it('inherits', () => log('inherits'));
  it('explicit1', { repeat: 1 }, () => log('explicit1'));
  it('explicit2', { repeat: 2 }, () => log('explicit2'));
  describe('inner2', { repeat: 2 }, () => {
    it('inner', () => log('inner'));
  });
  describe('implicit', () => {
    it('nested-inherits', () => log('nested-inherits'));
  });
});

test('parent', { repeat: 3 }, async (t) => {
  log('parent');
  await t.test('child-default', () => log('child-default'));
  await t.test('child-explicit', { repeat: 2 }, () => log('child-explicit'));
  await test('global-in-body', () => log('global-in-body'));
  await describe('suite-in-body', { repeat: 2 }, () => {
    before(() => log('suite-before'));
    after(() => log('suite-after'));
    it('suite-child', () => log('suite-child'));
  });
  await describe('implicit-suite-in-body', () => {
    it('implicit-child', () => log('implicit-child'));
  });
});

test('single-parent', { repeat: 1 }, async (t) => {
  await t.test('single-child', () => log('single-child'));
});

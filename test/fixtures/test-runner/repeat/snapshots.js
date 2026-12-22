'use strict';
const { suite, test } = require('node:test');

test('two values', (t) => {
  t.assert.snapshot({ a: 1 });
  t.assert.snapshot('second');
});

suite('dupes', () => {
  test('same', async (t) => {
    await new Promise(setImmediate);
    t.assert.snapshot('A');
  });
  test('same', (t) => {
    t.assert.snapshot('B');
  });
});

test('repeated parent', async (t) => {
  await t.test('child', (ct) => {
    ct.assert.snapshot('child value');
  });
});

test('file snapshot', (t) => {
  t.assert.fileSnapshot('file value', require('node:path').join(__dirname, 'file-value.snap'));
});

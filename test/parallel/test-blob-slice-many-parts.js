'use strict';

const common = require('../common');
const assert = require('assert');
const { Blob, constants } = require('buffer');

const parts = Array.from({ length: 513 }, (_, i) => {
  if (i >= 64 && i < 192) return '';
  return `${i}:`;
});
const bytes = parts.join('');
const source = new Blob(parts.map((part, i) => (i % 3 ? part : new Blob([part]))));
const boundary = bytes.indexOf('192:');

async function checkSlices() {
  for (const start of [0, boundary - 1, boundary, boundary + 1, -9, bytes.length]) {
    const slice = source.slice(start);
    const expected = bytes.slice(start);
    assert.strictEqual(slice.size, expected.length);
    assert.strictEqual(await slice.slice(0, 12).text(), expected.slice(0, 12));
    assert.strictEqual(await slice.slice(-13).text(), expected.slice(-13));
  }

  const middle = source.slice(1, -1).slice();
  assert.strictEqual(await middle.text(), bytes.slice(1, -1));
  assert.strictEqual(await middle.slice(-9).text(), bytes.slice(-10, -1));

  if (constants.MAX_LENGTH > 2 ** 32) {
    const block = new Blob([new Uint8Array(65536)]);
    const megabyte = new Blob(Array(16).fill(block));
    const large = new Blob([...Array(4096).fill(megabyte), 'tail']);
    assert.strictEqual(await large.slice(2 ** 32 + 1).text(), 'ail');
  }
}

checkSlices().then(common.mustCall());

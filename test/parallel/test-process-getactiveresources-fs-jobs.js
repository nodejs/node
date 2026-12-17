'use strict';

const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('node:assert');
const fs = require('node:fs');
const { promisify } = require('node:util');

tmpdir.refresh();
const file = tmpdir.resolve('file.txt');

function countActive(name) {
  return process.getActiveResourcesInfo().filter((type) => type === name).length;
}

async function checkActive(name, start) {
  const before = countActive(name);
  const pending = start();
  assert.strictEqual(countActive(name), before + 1, name);
  try {
    return await pending;
  } finally {
    // Let the native completion callback finish cleaning up the request.
    await new Promise(setImmediate);
    assert.strictEqual(countActive(name), before, name);
  }
}

async function main() {
  const writeFile = promisify(fs.writeFile);
  const readFile = promisify(fs.readFile);

  await checkActive('FSReqCallback', () => writeFile(file, 'callback'));
  assert.strictEqual(
    await checkActive('FSReqCallback', () => readFile(file, 'utf8')),
    'callback',
  );
  await checkActive('FSReqPromise', () => fs.promises.writeFile(file, 'promise'));
  assert.strictEqual(
    await checkActive('FSReqPromise', () => fs.promises.readFile(file, 'utf8')),
    'promise',
  );
  await assert.rejects(
    checkActive('FSReqPromise', () => fs.promises.readFile(tmpdir.resolve('missing'))),
    { code: 'ENOENT' },
  );
}

main().then(common.mustCall());

'use strict';

const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const { test } = require('node:test');
const { createWebReadable } = require('fs');
const { Buffer } = require('buffer');
const { open, writeFile } = require('fs/promises');
const {
  mkdirSync,
  openSync,
} = require('fs');
const path = require('path');

const dir = tmpdir.resolve('webstream-read');
mkdirSync(dir, { recursive: true });

const data = Buffer.from('The quick brown fox jumps over the lazy dog.');

function tmp(name) {
  return path.join(dir, name);
}

async function collect(stream) {
  const chunks = [];
  for await (const chunk of stream) {
    chunks.push(chunk);
  }
  return Buffer.concat(chunks);
}

async function collectStrings(stream) {
  let out = '';
  for await (const chunk of stream) {
    out += chunk;
  }
  return out;
}

test('reads the whole file as bytes', async () => {
  const file = tmp('read-all.txt');
  await writeFile(file, data);
  assert.deepStrictEqual(await collect(createWebReadable(file)), data);
});

test('supports start/end range', async () => {
  const file = tmp('read-range.txt');
  await writeFile(file, data);
  const result = await collect(createWebReadable(file, { start: 4, end: 15 }));
  assert.deepStrictEqual(result, data.subarray(4, 16));
});

test('accepts a FileHandle and closes it when autoClose', async () => {
  const file = tmp('read-handle.txt');
  await writeFile(file, data);
  const handle = await open(file, 'r');
  handle.on('close', common.mustCall());
  const stream = createWebReadable(null, { fd: handle, autoClose: true });
  assert.deepStrictEqual(await collect(stream), data);
});

test('accepts an fd', async () => {
  const file = tmp('read-fd.txt');
  await writeFile(file, data);
  const fd = openSync(file, 'r');
  const stream = createWebReadable(null, { fd });
  assert.deepStrictEqual(await collect(stream), data);
});

test('supports the encoding option', async () => {
  const file = tmp('read-encoding.txt');
  await writeFile(file, 'héllo world');
  const stream = createWebReadable(file, { encoding: 'utf8' });
  assert.strictEqual(await collectStrings(stream), 'héllo world');
});

test('errors on a missing file', async () => {
  await assert.rejects(
    () => collect(createWebReadable(tmp('missing.txt'))),
    { code: 'ENOENT' },
  );
});

test('errors when reading a directory', async () => {
  await assert.rejects(
    () => collect(createWebReadable(dir)),
    (err) => err.code === 'EISDIR' || err.code === 'EPERM',
  );
});

test('errors when reading from a closed FileHandle', async () => {
  const file = tmp('read-closed.txt');
  await writeFile(file, data);
  const handle = await open(file, 'r');
  await handle.close();
  await assert.rejects(
    () => collect(createWebReadable(null, { fd: handle })),
    { code: 'EBADF' },
  );
});

test('throws on an invalid start/end range', () => {
  assert.throws(
    () => createWebReadable(tmp('read-range.txt'), { start: 5, end: 2 }),
    { code: 'ERR_OUT_OF_RANGE' },
  );
});

test('throws on an invalid fd type', () => {
  assert.throws(
    () => createWebReadable(null, { fd: 'bad' }),
    { code: 'ERR_INVALID_ARG_TYPE' },
  );
});

test('cancel closes the underlying resource', async () => {
  const file = tmp('read-cancel.txt');
  await writeFile(file, data);
  const handle = await open(file, 'r');
  const closed = new Promise((resolve) => handle.on('close', resolve));
  const stream = createWebReadable(null, { fd: handle, autoClose: true });
  const reader = stream.getReader();
  await reader.read();
  await reader.cancel();
  await closed;
});

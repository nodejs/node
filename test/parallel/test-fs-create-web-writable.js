'use strict';

const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const { test } = require('node:test');
const { createWebWritable, openSync, mkdirSync } = require('fs');
const { Buffer } = require('buffer');
const { open, readFile } = require('fs/promises');
const path = require('path');

const dir = tmpdir.resolve('webstream-write');
mkdirSync(dir, { recursive: true });

const data = Buffer.from('The quick brown fox jumps over the lazy dog.');

function tmp(name) {
  return path.join(dir, name);
}

async function writeAll(writable, chunks) {
  const writer = writable.getWriter();
  try {
    for (const chunk of chunks) {
      await writer.write(chunk);
    }
  } finally {
    await writer.close();
  }
}

test('writes a buffer to a file', async () => {
  const file = tmp('write-all.txt');
  const writable = createWebWritable(file);
  await writeAll(writable, [data]);
  assert.deepStrictEqual(await readFile(file), data);
});

test('writes string chunks using the encoding option', async () => {
  const file = tmp('write-string.txt');
  const writable = createWebWritable(file, { encoding: 'utf8' });
  await writeAll(writable, ['héllo ', 'world']);
  assert.strictEqual(await readFile(file, 'utf8'), 'héllo world');
});

test('supports the start option', async () => {
  const file = tmp('write-start.txt');
  await require('fs/promises').writeFile(file, '0123456789');
  const writable = createWebWritable(file, { start: 5, flags: 'r+' });
  await writeAll(writable, [Buffer.from('abc')]);
  assert.deepStrictEqual(await readFile(file), Buffer.from('01234abc89'));
});

test('advances the start offset across chunks', async () => {
  const file = tmp('write-start-multi.txt');
  await require('fs/promises').writeFile(file, '0123456789');
  const writable = createWebWritable(file, { start: 5, flags: 'r+' });
  await writeAll(writable, [Buffer.from('abc'), Buffer.from('def')]);
  assert.strictEqual(await readFile(file, 'utf8'), '01234abcdef');
});

test('accepts a FileHandle and closes it when autoClose', async () => {
  const file = tmp('write-handle.txt');
  const handle = await open(file, 'w');
  handle.on('close', common.mustCall());
  const writable = createWebWritable(null, { fd: handle, autoClose: true });
  await writeAll(writable, [data]);
  assert.deepStrictEqual(await readFile(file), data);
});

test('accepts an fd', async () => {
  const file = tmp('write-fd.txt');
  const fd = openSync(file, 'w');
  const writable = createWebWritable(null, { fd, autoClose: true });
  await writeAll(writable, [data]);
  assert.deepStrictEqual(await readFile(file), data);
});

test('applies backpressure and writes all chunks', async () => {
  const file = tmp('write-backpressure.txt');
  const writable = createWebWritable(file, { highWaterMark: 16 * 1024 });
  const chunk = Buffer.alloc(1024, 0x62);
  await writeAll(writable, Array.from({ length: 100 }, () => chunk));
  const result = await readFile(file);
  assert.strictEqual(result.length, 100 * 1024);
  assert.deepStrictEqual(result.subarray(0, 1024), chunk);
});

test('errors when writing an invalid chunk', async () => {
  const file = tmp('write-invalid.txt');
  const writable = createWebWritable(file);
  const writer = writable.getWriter();
  await assert.rejects(
    writer.write({ not: 'a chunk' }),
    { code: 'ERR_INVALID_ARG_TYPE' },
  );
  await writer.abort();
});

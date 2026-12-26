'use strict';

const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const { test } = require('node:test');
const { createWebWritable, openSync, mkdirSync } = require('fs');
const { Buffer } = require('buffer');
const { open, readFile } = require('fs/promises');
const path = require('path');
const fs = require('fs');
const {
  getDefaultHighWaterMark,
  setDefaultHighWaterMark,
} = require('stream');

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

test('closes the file when an invalid chunk is written', async () => {
  const file = tmp('write-invalid-close.txt');
  const { close } = fs;
  let closedFd;
  fs.close = common.mustCall((fd, cb) => {
    closedFd = fd;
    close(fd, cb);
  });
  try {
    const writer = createWebWritable(file).getWriter();
    await assert.rejects(writer.write({}), { code: 'ERR_INVALID_ARG_TYPE' });
    // Aborting the errored stream must not close the fd a second time.
    await writer.abort();
  } finally {
    fs.close = close;
  }
  assert.throws(() => fs.fstatSync(closedFd), { code: 'EBADF' });
});

test('closes the FileHandle when a write fails', async () => {
  const file = tmp('write-error-handle.txt');
  const handle = await open(file, 'w');
  handle.on('close', common.mustCall());
  const error = new Error('write failed');
  handle.write = common.mustCall(() => Promise.reject(error));
  const writer = createWebWritable(null, { fd: handle }).getWriter();
  await assert.rejects(writer.write(data), error);
  assert.strictEqual(handle.fd, -1);
  await writer.abort();
});

test('does not close the FileHandle on failure without autoClose', async () => {
  const file = tmp('write-error-noautoclose.txt');
  const handle = await open(file, 'w');
  handle.on('close', common.mustNotCall());
  const error = new Error('write failed');
  const { write } = handle;
  handle.write = () => Promise.reject(error);
  const writer = createWebWritable(null, { fd: handle, autoClose: false })
    .getWriter();
  await assert.rejects(writer.write(data), error);
  handle.write = write;
  handle.removeAllListeners('close');
  await handle.close();
});

test('retries writes that write zero bytes', async () => {
  const file = tmp('write-zero-retry.txt');
  const handle = await open(file, 'w');
  const { write } = handle;
  let calls = 0;
  handle.write = common.mustCall((...args) => {
    if (calls++ < 2) return Promise.resolve({ bytesWritten: 0 });
    return Reflect.apply(write, handle, args);
  }, 3);
  await writeAll(createWebWritable(null, { fd: handle }), [data]);
  assert.deepStrictEqual(await readFile(file), data);
});

test('fails after repeated zero-byte writes', async () => {
  const file = tmp('write-zero-fail.txt');
  const handle = await open(file, 'w');
  handle.on('close', common.mustCall());
  handle.write = () => Promise.resolve({ bytesWritten: 0 });
  const writer = createWebWritable(null, { fd: handle }).getWriter();
  await assert.rejects(writer.write(data), {
    code: 'ERR_OPERATION_FAILED',
    message: /write failed/,
  });
  assert.strictEqual(handle.fd, -1);
});

test('supports Buffer encodings for string chunks', async () => {
  const file = tmp('write-hex.txt');
  await writeAll(createWebWritable(file, { encoding: 'hex' }), ['6869', '21']);
  assert.strictEqual(await readFile(file, 'utf8'), 'hi!');
});

test('throws on an unknown encoding', () => {
  assert.throws(
    () => createWebWritable(tmp('write-bogus.txt'), { encoding: 'bogus' }),
    { code: 'ERR_INVALID_ARG_VALUE' },
  );
});

test('validates highWaterMark', () => {
  for (const highWaterMark of [-1, 1.5, NaN]) {
    assert.throws(
      () => createWebWritable(tmp('write-hwm.txt'), { highWaterMark }),
      { code: 'ERR_OUT_OF_RANGE', message: /options\.highWaterMark/ },
    );
  }
  for (const highWaterMark of ['x', {}]) {
    assert.throws(
      () => createWebWritable(tmp('write-hwm.txt'), { highWaterMark }),
      { code: 'ERR_INVALID_ARG_TYPE', message: /options\.highWaterMark/ },
    );
  }
});

test('uses the highWaterMark set by stream.setDefaultHighWaterMark()', async () => {
  const file = tmp('write-default-hwm.txt');
  // Without a user default, the writable defaults to 16 KiB.
  let writer = createWebWritable(file).getWriter();
  assert.strictEqual(writer.desiredSize, 16 * 1024);
  await writer.close();

  const previous = getDefaultHighWaterMark(false);
  setDefaultHighWaterMark(false, 1234);
  try {
    writer = createWebWritable(file).getWriter();
    assert.strictEqual(writer.desiredSize, 1234);
    await writer.close();
  } finally {
    setDefaultHighWaterMark(false, previous);
  }
});

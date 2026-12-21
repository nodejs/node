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
const fs = require('fs');
const {
  getDefaultHighWaterMark,
  setDefaultHighWaterMark,
} = require('stream');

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

test('reads via a BYOB reader into provided buffers', async () => {
  const file = tmp('byob-read.txt');
  await writeFile(file, data);
  const reader = createWebReadable(file).getReader({ mode: 'byob' });
  const chunks = [];
  let result;
  do {
    result = await reader.read(Buffer.alloc(8));
    if (result.value) chunks.push(Buffer.from(result.value));
  } while (!result.done);
  assert.deepStrictEqual(Buffer.concat(chunks), data);
});

test('detaches the buffer provided to a BYOB read', async () => {
  const file = tmp('byob-detach.txt');
  await writeFile(file, data);
  const reader = createWebReadable(file).getReader({ mode: 'byob' });
  const buffer = Buffer.allocUnsafeSlow(16);
  const result = await reader.read(buffer);
  // The BYOB read transfers (detaches) the caller's buffer.
  assert.strictEqual(buffer.buffer.byteLength, 0);
  assert.strictEqual(result.value.byteLength, 16);
  await reader.cancel();
});

test('does not reuse the same buffer across reads', async () => {
  const file = tmp('no-reuse.txt');
  const big = Buffer.alloc(200 * 1024, 0x61);
  await writeFile(file, big);
  const reader = createWebReadable(file).getReader();
  const first = await reader.read();
  const firstLen = first.value.length;
  const firstCopy = Buffer.from(first.value);
  // Mutating the first chunk must not corrupt the next chunk.
  first.value.fill(0x00);
  const second = await reader.read();
  assert.deepStrictEqual(
    Buffer.from(second.value),
    big.subarray(firstLen, firstLen + second.value.length),
  );
  assert.deepStrictEqual(firstCopy, big.subarray(0, firstLen));
  await reader.cancel();
});

test('closes the FileHandle when a read fails', async () => {
  const file = tmp('read-error-handle.txt');
  await writeFile(file, data);
  const handle = await open(file, 'r');
  handle.on('close', common.mustCall());
  const error = new Error('read failed');
  handle.read = common.mustCall(() => Promise.reject(error));
  await assert.rejects(() => collect(createWebReadable(null, { fd: handle })), error);
  assert.strictEqual(handle.fd, -1);
});

test('closes the fd when a read fails', async () => {
  const file = tmp('read-error-fd.txt');
  await writeFile(file, data);
  const fd = openSync(file, 'r');
  const error = new Error('read failed');
  const { read, close } = fs;
  fs.read = common.mustCall((...args) => args.at(-1)(error));
  fs.close = common.mustCall((closeFd, cb) => {
    assert.strictEqual(closeFd, fd);
    close(closeFd, cb);
  });
  try {
    await assert.rejects(() => collect(createWebReadable(null, { fd })), error);
  } finally {
    fs.read = read;
    fs.close = close;
  }
  assert.throws(() => fs.fstatSync(fd), { code: 'EBADF' });
});

test('does not close the fd on a read failure without autoClose', async () => {
  const file = tmp('read-error-noautoclose.txt');
  await writeFile(file, data);
  const handle = await open(file, 'r');
  handle.on('close', common.mustNotCall());
  const error = new Error('read failed');
  const { read } = handle;
  handle.read = () => Promise.reject(error);
  await assert.rejects(
    () => collect(createWebReadable(null, { fd: handle, autoClose: false })),
    error,
  );
  handle.read = read;
  handle.removeAllListeners('close');
  await handle.close();
});

test('supports Buffer encodings like createReadStream', async () => {
  const file = tmp('read-encodings.txt');
  const bytes = Buffer.from([0x80, 0x99, 0xe9, 0x41, 0xff]);
  await writeFile(file, bytes);
  for (const encoding of ['hex', 'base64', 'base64url', 'latin1', 'binary',
                          'ascii', 'ucs2', 'utf16le', 'utf8']) {
    assert.strictEqual(
      await collectStrings(createWebReadable(file, { encoding })),
      bytes.toString(encoding),
      encoding,
    );
  }
});

test('decodes multi-byte characters split across chunks', async () => {
  const file = tmp('read-split.txt');
  const text = 'héllo wörld 🦊';
  await writeFile(file, text);
  for (const encoding of ['utf8', 'utf16le', 'base64', 'hex']) {
    const expected = Buffer.from(text).toString(encoding);
    for (const highWaterMark of [1, 2, 3]) {
      assert.strictEqual(
        await collectStrings(createWebReadable(file, { encoding, highWaterMark })),
        expected,
        `${encoding} with highWaterMark ${highWaterMark}`,
      );
    }
  }
});

test('throws on an unknown encoding', () => {
  assert.throws(
    () => createWebReadable(tmp('read-all.txt'), { encoding: 'bogus' }),
    { code: 'ERR_INVALID_ARG_VALUE' },
  );
});

test('validates highWaterMark', () => {
  for (const highWaterMark of [-1, 1.5, NaN]) {
    assert.throws(
      () => createWebReadable(tmp('read-all.txt'), { highWaterMark }),
      { code: 'ERR_OUT_OF_RANGE', message: /options\.highWaterMark/ },
    );
  }
  for (const highWaterMark of ['x', {}]) {
    assert.throws(
      () => createWebReadable(tmp('read-all.txt'), { highWaterMark }),
      { code: 'ERR_INVALID_ARG_TYPE', message: /options\.highWaterMark/ },
    );
  }
});

test('reads with a highWaterMark of 0', async () => {
  const file = tmp('read-hwm0.txt');
  await writeFile(file, data);
  assert.deepStrictEqual(
    await collect(createWebReadable(file, { highWaterMark: 0 })), data);
});

test('reads with a default highWaterMark set to 0', async () => {
  const file = tmp('read-default-hwm0.txt');
  await writeFile(file, data);
  const previous = getDefaultHighWaterMark(false);
  setDefaultHighWaterMark(false, 0);
  try {
    assert.deepStrictEqual(await collect(createWebReadable(file)), data);
  } finally {
    setDefaultHighWaterMark(false, previous);
  }
});

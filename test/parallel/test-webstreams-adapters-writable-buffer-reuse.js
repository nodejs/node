'use strict';
require('../common');
const assert = require('node:assert/strict');
const { once } = require('node:events');
const fs = require('node:fs');
const net = require('node:net');
const { Writable } = require('node:stream');
const { buffer } = require('node:stream/consumers');
const test = require('node:test');
const { createDeflate, createGzip, gunzipSync, inflateSync } = require('node:zlib');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

test('fs.WriteStream preserves bytes after writer.write() resolves', async () => {
  const path = tmpdir.resolve('output');
  const writer = Writable.toWeb(fs.createWriteStream(path)).getWriter();
  const bytes = Uint8Array.of(0, 1, 0);
  const view = bytes.subarray(1, 2);
  const chunk = Buffer.from(view.buffer, view.byteOffset, view.byteLength);

  await writer.write(chunk);
  view[0] = 2;
  await writer.write(view);
  view[0] = 3;
  await writer.write(new DataView(view.buffer, view.byteOffset, view.byteLength));
  view[0] = 4;
  await writer.close();

  assert.deepStrictEqual(await fs.promises.readFile(path), Buffer.from([1, 2, 3]));
});

test('fs.WriteStream accepts a detached Buffer as an empty write', async () => {
  const path = tmpdir.resolve('empty');
  const writer = Writable.toWeb(fs.createWriteStream(path)).getWriter();
  const chunk = Buffer.alloc(1);
  chunk.buffer.transfer();

  await writer.write(chunk);
  await writer.close();

  assert.strictEqual((await fs.promises.stat(path)).size, 0);
});

async function writeWithReusedBuffer(stream) {
  const writer = Writable.toWeb(stream).getWriter();
  const chunk = Buffer.from([1]);

  stream.cork();
  setImmediate(() => stream.uncork());
  await writer.write(chunk);
  chunk[0] = 2;
  await writer.write(chunk);
  chunk[0] = 3;
  return writer;
}

test('net.Socket preserves batched writes on buffer reuse', async (t) => {
  const server = net.createServer();
  t.after(() => server.close());
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');

  const connected = once(server, 'connection');
  const peer = net.connect(server.address().port, '127.0.0.1');
  t.after(() => peer.destroy());
  const [socket] = await connected;
  t.after(() => socket.destroy());
  const writev = t.mock.method(socket, '_writev');
  const writer = await writeWithReusedBuffer(socket);
  const [, received] = await Promise.all([writer.close(), buffer(peer)]);
  assert.deepStrictEqual(received, Buffer.from([1, 2]));
  assert.strictEqual(writev.mock.callCount(), 1);
  assert.strictEqual(writev.mock.calls[0].arguments[0].length, 2);
});

for (const [name, create, decompress] of [
  ['Gzip', createGzip, gunzipSync],
  ['Deflate', createDeflate, inflateSync],
]) {
  test(`${name} preserves buffered writes on buffer reuse`, async () => {
    const stream = create();
    const compressed = buffer(stream);
    const writer = await writeWithReusedBuffer(stream);
    assert.strictEqual(stream.writableLength, 2);
    await writer.close();

    assert.deepStrictEqual(decompress(await compressed), Buffer.from([1, 2]));
  });
}

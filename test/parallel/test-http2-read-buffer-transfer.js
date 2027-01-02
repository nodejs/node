'use strict';

const common = require('../common');
if (!common.hasCrypto) common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const net = require('net');
const {
  DataFrame,
  HeadersFrame,
  PingFrame,
  SettingsFrame,
  kClientMagic,
  kFakeRequestHeaders,
} = require('../common/http2');

// Transferring the ArrayBuffer that backs a received chunk from inside a
// 'data' listener must not affect the frames that follow in the same read.

const first = Buffer.alloc(100, 'a');
const second = Buffer.alloc(50, 'b');
const third = Buffer.alloc(20, 'c');

const transfers = [
  (chunk) => chunk.buffer.transfer(chunk.byteOffset + chunk.byteLength),
  (chunk) => chunk.buffer.transfer(),
  (chunk) => chunk.buffer.transfer(0),
  (chunk) => structuredClone(chunk.buffer, { transfer: [chunk.buffer] }),
];

const server = http2.createServer();
let conn;

server.on('stream', common.mustCall((stream) => {
  const transfer = transfers[(stream.id - 1) / 2];
  const chunks = [];

  stream.on('data', common.mustCallAtLeast((chunk) => {
    chunks.push(Buffer.from(chunk));
    const ab = chunk.buffer;
    transfer(chunk);
    assert.strictEqual(ab.byteLength, 0);
  }));

  stream.on('end', common.mustCall(() => {
    assert.deepStrictEqual(Buffer.concat(chunks),
                           Buffer.concat([first, second, third]));
    stream.respond({ ':status': 200 }, { endStream: true });
    if (stream.id === transfers.length * 2 - 1) {
      conn.destroy();
      server.close();
    }
  }));

  conn.write(Buffer.concat([
    new DataFrame(stream.id, first).data,
    new PingFrame().data,
    new DataFrame(stream.id, second).data,
    new DataFrame(stream.id, third, 0, true).data,
  ]));
}, transfers.length));

server.listen(0, common.mustCall(() => {
  conn = net.connect(server.address().port);
  conn.write(Buffer.concat([
    kClientMagic,
    new SettingsFrame().data,
    ...transfers.map((_, i) =>
      new HeadersFrame(i * 2 + 1, kFakeRequestHeaders).data),
  ]));
  conn.resume();
}));

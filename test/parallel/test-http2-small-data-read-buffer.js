'use strict';

// A small chunk of data must not keep the whole buffer that was read from the
// socket alive, because that is not included in maxSessionMemory.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');
const net = require('net');
const h2test = require('../common/http2');

const kCount = 20;
const kPadding = 16384;

const server = http2.createServer();
let count = 0;
server.on('stream', common.mustCall((stream) => {
  const chunks = [];
  stream.on('data', (chunk) => {
    // Chunks may share a buffer, so detaching it must not affect later ones.
    if (++count === 5) {
      const copy = Buffer.from(chunk);
      for (let i = 0; i < chunks.length; i++) chunks[i] = Buffer.from(chunks[i]);
      structuredClone(chunk.buffer, { transfer: [chunk.buffer] });
      chunk = copy;
    }
    chunks.push(chunk);
  });
  stream.on('end', common.mustCall(() => {
    assert.strictEqual(Buffer.concat(chunks).toString(), 'x'.repeat(kCount));
    for (const chunk of chunks.slice(5))
      assert.ok(chunk.buffer.byteLength < 1024, `${chunk.buffer.byteLength}`);
    stream.session.destroy();
    server.close();
  }));
}));

server.listen(0, common.mustCall(() => {
  const client = net.connect(server.address().port);
  client.on('error', () => {});
  client.resume();

  const parts = [
    h2test.kClientMagic,
    new h2test.SettingsFrame().data,
    new h2test.HeadersFrame(1, h2test.kFakeRequestHeaders, 0, false).data,
  ];
  for (let i = 0; i < kCount; i++) {
    parts.push(
      new h2test.DataFrame(1, Buffer.from('x'), 0, i === kCount - 1).data,
      // Frames of an unknown type are ignored.
      new h2test.Frame(kPadding, 0xbe, 0, 0).data,
      Buffer.alloc(kPadding));
  }
  client.write(Buffer.concat(parts));
}));

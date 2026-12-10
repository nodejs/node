'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const test = require('node:test');

function run({ readSize, total, initialWindowSize, maxSessionMemory }, callback) {
  const options = {};
  if (maxSessionMemory !== undefined) {
    options.maxSessionMemory = maxSessionMemory;
  }
  if (initialWindowSize !== undefined) {
    options.settings = { initialWindowSize };
  }

  let received = 0;
  const server = http2.createServer(options);
  server.on('stream', common.mustCall((stream) => {
    stream.on('error', () => {});
    stream.on('readable', () => {
      let chunk;
      while ((chunk = stream.read(readSize)) !== null) {
        received += chunk.length;
      }
    });
    stream.on('end', common.mustCall(() => {
      const chunk = stream.read();
      if (chunk !== null) {
        received += chunk.length;
      }
      assert.strictEqual(received, total);
      stream.respond();
      stream.end();
    }));
  }));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    client.on('error', () => {});
    const request = client.request({ ':method': 'POST' });
    request.on('error', () => {});
    request.on('end', common.mustCall(() => {
      client.close();
      server.close(callback);
    }));
    request.resume();
    request.end(Buffer.alloc(total, 0x61));
  }));
}

for (const arg of [
  {
    readSize: 5 * 1024 * 1024,
    total: 6 * 1024 * 1024,
    maxSessionMemory: 16,
  },
  {
    readSize: 5 * 1024 * 1024,
    total: 6 * 1024 * 1024,
  },
  {
    readSize: 70_000,
    total: 80_000,
    initialWindowSize: 65_535,
    maxSessionMemory: 16,
  },
]) {
  test(JSON.stringify(arg), (_, done) => run(arg, done));
}

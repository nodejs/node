'use strict';

// Trailers must still be sent when the body is empty and ended before the
// HEADERS frame is submitted, rather than ending the stream on HEADERS.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

const { NGHTTP2_FLAG_END_STREAM } = http2.constants;
const trailers = { 'x-trailer': 'value' };

async function withServer(server, fn) {
  await new Promise((resolve) => server.listen(0, resolve));
  const client = http2.connect(`http://localhost:${server.address().port}`);
  try {
    await fn(client);
  } finally {
    client.close();
    server.close();
  }
}

function fetchResponse(client, headers, options) {
  return new Promise((resolve) => {
    const req = client.request(headers, options);
    const result = { body: '', trailers: null, flags: null };
    req.on('response', common.mustCall((headers, flags) => {
      result.flags = flags;
    }));
    req.on('trailers', (headers) => { result.trailers = headers; });
    req.setEncoding('utf8');
    req.on('data', (chunk) => { result.body += chunk; });
    req.on('close', common.mustCall(() => resolve(result)));
  });
}

async function testServerResponse(server) {
  await withServer(server, common.mustCall(async (client) => {
    const result = await fetchResponse(client, { ':path': '/' });
    assert.strictEqual(result.flags & NGHTTP2_FLAG_END_STREAM, 0);
    assert.strictEqual(result.body, '');
    assert.strictEqual(result.trailers['x-trailer'], 'value');
  }));
}

async function testClientRequest(headers, options) {
  const server = http2.createServer();
  const receivedTrailers = new Promise((resolve) => {
    server.on('stream', common.mustCall((stream) => {
      stream.on('trailers', common.mustCall(resolve));
      stream.respond({ ':status': 200 });
      stream.end();
      stream.resume();
    }));
  });
  await withServer(server, common.mustCall(async (client) => {
    const req = client.request(headers, options);
    req.on('wantTrailers', common.mustCall(() => req.sendTrailers(trailers)));
    req.resume();
    const received = await receivedTrailers;
    assert.strictEqual(received['x-trailer'], 'value');
  }));
}

(async () => {
  // Server response with endStream can still send trailers
  await testServerResponse(http2.createServer().on('stream', common.mustCall((stream) => {
    stream.on('wantTrailers', common.mustCall(() => stream.sendTrailers(trailers)));
    stream.respond({ ':status': 200 }, { endStream: true, waitForTrailers: true });
  })));

  // Server stream ended before respond() can still send trailers
  await testServerResponse(http2.createServer().on('stream', common.mustCall((stream) => {
    stream.on('wantTrailers', common.mustCall(() => stream.sendTrailers(trailers)));
    stream.end();
    stream.respond({ ':status': 200 }, { waitForTrailers: true });
  })));

  // Compat response with trailers added before empty end() sends trailers
  await testServerResponse(http2.createServer(common.mustCall((req, res) => {
    res.addTrailers(trailers);
    res.end();
  })));

  // With no 'wantTrailers' listener, the stream still finishes cleanly.
  {
    const server = http2.createServer().on('stream', common.mustCall((stream) => {
      stream.respond({ ':status': 200 }, { endStream: true, waitForTrailers: true });
    }));
    await withServer(server, common.mustCall(async (client) => {
      const result = await fetchResponse(client, { ':path': '/' });
      assert.strictEqual(result.body, '');
      assert.strictEqual(result.trailers, null);
    }));
  }

  // Client GET with waitForTrailers, which ends the stream by default,
  // does still send trailers:
  await testClientRequest({ ':path': '/' }, { waitForTrailers: true });
  // Client POST with endStream and waitForTrailers can still send trailers:
  await testClientRequest({ ':path': '/', ':method': 'POST' },
                          { endStream: true, waitForTrailers: true });
})().then(common.mustCall());

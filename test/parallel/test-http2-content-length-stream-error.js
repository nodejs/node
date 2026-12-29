'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');

// A response body exceeding Content-Length is a stream error. The client
// must still be able to use the session after resetting that stream.
const server = http2.createServer();
server.on('session', common.mustCall());
server.on('stream', common.mustCall((stream, headers) => {
  if (headers[':path'] === '/bad') {
    stream.on('error', common.expectsError({ code: 'ERR_HTTP2_STREAM_ERROR' }));
    stream.respond({ 'content-length': 1 });
    // Keep the stream open until the client resets it.
    stream.write('ab');
    return;
  }
  stream.end('ok');
}, 2));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  const req = client.request({ ':path': '/bad' });
  req.on('error', common.expectsError({ code: 'ERR_HTTP2_STREAM_ERROR' }));
  req.on('close', common.mustCall(() => {
    assert.strictEqual(req.rstCode, http2.constants.NGHTTP2_PROTOCOL_ERROR);
    const next = client.request();
    next.on('response', common.mustCall((headers) => {
      assert.strictEqual(headers[':status'], 200);
    }));
    let body = '';
    next.setEncoding('utf8');
    next.on('data', (chunk) => { body += chunk; });
    next.on('end', common.mustCall(() => {
      assert.strictEqual(body, 'ok');
      client.close();
      server.close();
    }));
  }));
  req.resume();
}));

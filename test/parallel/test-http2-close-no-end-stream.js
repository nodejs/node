'use strict';

// close() on a stream whose writable side is still open must reset the
// stream, not end it with END_STREAM, so the peer cannot mistake a truncated
// body for a complete one.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');
const { NGHTTP2_CANCEL, NGHTTP2_INTERNAL_ERROR } = http2.constants;

// Server close() after a partial response must reach the client as an error.
{
  const server = http2.createServer();
  server.on('stream', common.mustCall((stream) => {
    stream.respond();
    stream.on('error', common.expectsError({
      code: 'ERR_HTTP2_STREAM_ERROR',
    }));
    stream.write('partial', common.mustCall(() => {
      stream.close(NGHTTP2_INTERNAL_ERROR);
    }));
  }));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    const req = client.request();
    req.resume();
    req.on('end', common.mustNotCall());
    req.on('error', common.expectsError({
      code: 'ERR_HTTP2_STREAM_ERROR',
    }));
    req.on('close', common.mustCall(() => {
      assert.strictEqual(req.rstCode, NGHTTP2_INTERNAL_ERROR);
      client.close();
      server.close();
    }));
  }));
}

// Client close() of an unfinished upload must reach the server as a reset.
{
  const server = http2.createServer();
  server.on('stream', common.mustCall((stream) => {
    stream.respond({}, { endStream: true });
    stream.resume();
    stream.on('close', common.mustCall(() => {
      assert.strictEqual(stream.rstCode, NGHTTP2_CANCEL);
      server.close();
    }));
  }));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    const req = client.request({ ':method': 'POST' });
    req.write('partial');
    req.resume();
    req.on('end', common.mustCall(() => req.close(NGHTTP2_CANCEL)));
    req.on('close', common.mustCall(() => client.close()));
  }));
}

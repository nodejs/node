'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

// Refs: https://github.com/nodejs/node/issues/68283
//
// Http2ServerResponse extends the legacy Stream and, unlike http.ServerResponse,
// exposed no `closed`/`destroyed` state. stream.finished() relies on that state
// to call back immediately for an already-closed stream, so a reset response
// (e.g. the client canceled the stream before the handler answered) never
// called back and resources held in the finished() callback leaked.

const assert = require('assert');
const http2 = require('http2');
const { finished } = require('stream');

// A response whose stream is reset by the peer before it is fully sent must
// report closed/destroyed and make finished() call back with
// ERR_STREAM_PREMATURE_CLOSE.
{
  const server = http2.createServer(common.mustCall((req, res) => {
    res.on('close', common.mustCall(() => {
      assert.strictEqual(res.closed, true);
      assert.strictEqual(res.destroyed, true);
      finished(res, common.mustCall((err) => {
        assert.strictEqual(err.code, 'ERR_STREAM_PREMATURE_CLOSE');
        server.close();
      }));
    }));
    // Send headers so the client knows the handler ran before it resets.
    res.flushHeaders();
  }));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    const req = client.request({ ':path': '/' });
    req.on('error', () => {});
    req.on('response', common.mustCall(() => {
      req.close(http2.constants.NGHTTP2_CANCEL);
    }));
    req.on('close', common.mustCall(() => client.close()));
    req.resume();
  }));
}

// A response that completes cleanly also reports closed/destroyed after the
// stream closes, and finished() must not report an error.
{
  const server = http2.createServer(common.mustCall((req, res) => {
    res.on('close', common.mustCall(() => {
      assert.strictEqual(res.closed, true);
      assert.strictEqual(res.destroyed, true);
      finished(res, common.mustCall((err) => {
        assert.strictEqual(err, undefined);
        server.close();
      }));
    }));
    res.end('hello');
  }));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    const req = client.request({ ':path': '/' });
    req.on('error', () => {});
    req.on('data', common.mustCall());
    req.on('end', common.mustCall(() => client.close()));
    req.end();
  }));
}

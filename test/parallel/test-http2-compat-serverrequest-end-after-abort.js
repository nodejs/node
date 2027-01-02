'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

// A request whose stream is reset by the peer before END_STREAM has an
// incomplete body. Like http1, the compat request must not emit 'end' for it.

const assert = require('assert');
const http2 = require('http2');
const { finished } = require('stream');

const codes = [
  http2.constants.NGHTTP2_NO_ERROR,
  http2.constants.NGHTTP2_CANCEL,
];

const server = http2.createServer(common.mustCall((req, res) => {
  // Tell the client the partial body arrived, so it can reset the stream.
  req.once('data', common.mustCall(() => res.writeHead(200).flushHeaders()));
  req.on('end', common.mustNotCall());
  req.on('aborted', common.mustCall());
  req.on('error', common.expectsError({ code: 'ERR_HTTP2_STREAM_ABORTED' }));
  req.on('close', common.mustCall(() => {
    assert.strictEqual(req.aborted, true);
    assert.strictEqual(req.readableEnded, false);
  }));
  finished(req, common.mustCall((err) => {
    assert.ok(err);
  }));
}, codes.length));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  let pending = codes.length;

  for (const code of codes) {
    const req = client.request({
      ':method': 'POST',
      'content-length': '1000',
    });
    req.on('error', () => {});
    req.on('close', common.mustCall(() => {
      if (--pending === 0) {
        client.close();
        server.close();
      }
    }));
    // Send part of the body, then reset the stream without END_STREAM once
    // the server has seen it.
    req.write('{"action":"partial"}');
    req.on('response', common.mustCall(() => req.close(code)));
  }
}));

// A complete body followed by a reset still ends the request normally.
{
  const server = http2.createServer(common.mustCall((req, res) => {
    let body = '';
    req.setEncoding('utf8');
    req.on('data', (chunk) => body += chunk);
    req.on('end', common.mustCall(() => {
      assert.strictEqual(body, 'complete');
      res.writeHead(200).flushHeaders();
    }));
    req.on('error', common.mustNotCall());
  }));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    const req = client.request({ ':method': 'POST' });
    req.on('error', () => {});
    req.on('response', common.mustCall(() => {
      req.close(http2.constants.NGHTTP2_CANCEL);
    }));
    req.on('close', common.mustCall(() => {
      client.close();
      server.close();
    }));
    req.end('complete');
  }));
}

// A stream closed locally by the server before the peer sends END_STREAM also
// has an incomplete body and must not emit 'end'.
{
  const server = http2.createServer(common.mustCall((req, res) => {
    req.once('data', common.mustCall(() => {
      // Tear the stream down locally while the body is still in flight.
      req.stream.destroy();
    }));
    req.on('end', common.mustNotCall());
    req.on('aborted', common.mustCall());
    req.on('error', common.mustNotCall());
    req.on('close', common.mustCall(() => {
      assert.strictEqual(req.aborted, true);
      assert.strictEqual(req.readableEnded, false);
    }));
    finished(req, common.mustCall((err) => {
      assert.ok(err);
    }));
  }));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    const req = client.request({
      ':method': 'POST',
      'content-length': '1000',
    });
    req.on('error', () => {});
    req.on('close', common.mustCall(() => {
      client.close();
      server.close();
    }));
    req.write('{"action":"partial"}');
  }));
}

// An unexpected session teardown mid-body also produces an incomplete request
// that must not emit 'end'.
{
  const server = http2.createServer(common.mustCall((req, res) => {
    req.once('data', common.mustCall(() => {
      req.stream.session.destroy();
    }));
    req.on('end', common.mustNotCall());
    req.on('aborted', common.mustCall());
    req.on('error', common.mustNotCall());
    req.on('close', common.mustCall(() => {
      assert.strictEqual(req.aborted, true);
      assert.strictEqual(req.readableEnded, false);
    }));
    finished(req, common.mustCall((err) => {
      assert.ok(err);
    }));
  }));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    // Depending on the timing, the client may get an ECONNRESET error before it
    // has read the GOAWAY frame that the server sends.
    client.on('error', (err) => {
      if (err.code !== 'ECONNRESET')
        throw err;
    });
    const req = client.request({
      ':method': 'POST',
      'content-length': '1000',
    });
    req.on('error', () => {});
    req.on('close', common.mustCall(() => {
      client.close();
      server.close();
    }));
    req.write('{"action":"partial"}');
  }));
}

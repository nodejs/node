'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const {
  NGHTTP2_CANCEL,
  NGHTTP2_INTERNAL_ERROR,
  NGHTTP2_NO_ERROR,
} = http2.constants;

for (const code of [NGHTTP2_INTERNAL_ERROR, NGHTTP2_CANCEL, NGHTTP2_NO_ERROR]) {
  const server = http2.createServer();
  server.on('stream', common.mustCall((stream) => {
    stream.pushStream({ ':path': '/style.css' }, common.mustSucceed((push) => {
      push.on('error', code === NGHTTP2_INTERNAL_ERROR ?
        common.expectsError({ code: 'ERR_HTTP2_STREAM_ERROR' }) :
        common.mustNotCall());
      push.respond({ ':status': 200 });
      if (code === NGHTTP2_NO_ERROR)
        push.end();
      else
        push.close(code);
      stream.respond({ ':status': 200 });
      stream.end('hello');
    }));
  }));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    const req = client.request({ ':path': '/' });
    let body = '';
    req.setEncoding('utf8');
    req.on('data', (chunk) => body += chunk);
    req.on('end', common.mustCall(() => {
      assert.strictEqual(body, 'hello');
      client.close();
      server.close();
    }));
    req.end();
  }));
}

{
  const server = http2.createServer();
  let client;
  server.on('stream', common.mustCall((stream) => {
    stream.pushStream({ ':path': '/style.css' }, common.mustSucceed((push) => {
      push.on('error', common.mustNotCall());
      push.on('close', common.mustCall(() => {
        assert.strictEqual(push.rstCode, NGHTTP2_CANCEL);
        client.close();
        server.close();
      }));
      push.setTimeout(common.platformTimeout(5000),
                      common.mustNotCall('Client did not cancel the pushed stream'));
      push.respond({ ':status': 200 });
      stream.respond({ ':status': 200 });
      stream.end('hello');
    }));
  }));

  server.listen(0, common.mustCall(() => {
    client = http2.connect(`http://localhost:${server.address().port}`);
    const req = client.request({ ':path': '/' });
    req.resume();
    req.end();
  }));
}

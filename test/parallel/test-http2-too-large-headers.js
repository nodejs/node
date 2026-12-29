'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const http2 = require('http2');
const assert = require('assert');

// Since 1.72.0, nghttp2 enforces the header list size limit before
// Node.js receives the oversized header.
const [major, minor] = process.versions.nghttp2.split('.').map(Number);
const expectedError = major > 1 || (major === 1 && minor >= 72) ?
  'NGHTTP2_PROTOCOL_ERROR' : 'NGHTTP2_ENHANCE_YOUR_CALM';

for (const prototype of ['maxHeaderListSize', 'maxHeaderSize']) {
  const server = http2.createServer({ settings: { [prototype]: 100 } });
  server.on('stream', common.mustNotCall());

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);

    client.on('remoteSettings', common.mustCall(() => {
      const req = client.request({ 'foo': 'a'.repeat(1000) });
      req.on('error', common.expectsError({
        code: 'ERR_HTTP2_STREAM_ERROR',
        name: 'Error',
        message: `Stream closed with error code ${expectedError}`
      }));
      req.on('close', common.mustCall(() => {
        assert.strictEqual(req.rstCode, http2.constants[expectedError]);
        server.close();
        client.close();
      }));
    }));

  }));
}

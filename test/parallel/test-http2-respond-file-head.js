'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const fixtures = require('../common/fixtures');
const assert = require('assert');
const fs = require('fs');
const http2 = require('http2');

// respondWithFile() and respondWithFD() answer HEAD requests with headers
// only, like respond() does.

const fname = fixtures.path('elipses.txt');
const size = String(fs.statSync(fname).size);
const fd = fs.openSync(fname, 'r');

const statCheck = common.mustCall((stat, headers) => {
  headers['x-size'] = String(stat.size);
}, 2);

const cases = {
  '/file': {
    respond: (stream) => stream.respondWithFile(fname),
    expected: { 'content-length': size },
  },
  '/file-stat': {
    respond: (stream) => stream.respondWithFile(fname, {}, { statCheck }),
    expected: { 'content-length': size, 'x-size': size },
  },
  '/fd': {
    respond: (stream) => stream.respondWithFD(fd, { 'content-length': size }),
    expected: { 'content-length': size },
  },
  '/fd-stat': {
    respond: (stream) => stream.respondWithFD(fd, {}, { statCheck }),
    expected: { 'x-size': size },
  },
  '/file-trailers': {
    respond: common.mustCall((stream) => {
      stream.on('wantTrailers', common.mustCall(() => {
        stream.sendTrailers({ 'x-trailer': 'value' });
      }));
      stream.respondWithFile(fname, {}, { waitForTrailers: true });
    }),
    expected: { 'content-length': size },
    trailers: true,
  },
};
const paths = Object.keys(cases);

const server = http2.createServer();
server.on('stream', common.mustCall((stream, headers) => {
  stream.on('close', common.mustCall(() => {
    assert.strictEqual(stream.rstCode, http2.constants.NGHTTP2_NO_ERROR);
  }));
  cases[headers[':path']].respond(stream);
}, paths.length));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  let remaining = paths.length;

  for (const path of paths) {
    const { expected, trailers } = cases[path];
    const req = client.request({ ':method': 'HEAD', ':path': path });

    req.on('response', common.mustCall((headers, flags) => {
      assert.strictEqual(headers[':status'], 200);
      for (const [name, value] of Object.entries(expected)) {
        assert.strictEqual(headers[name], value);
      }
      if (!trailers) {
        assert.ok(flags & http2.constants.NGHTTP2_FLAG_END_STREAM);
      }
    }));
    req.on('data', common.mustNotCall());
    if (trailers) {
      req.on('trailers', common.mustCall((headers) => {
        assert.strictEqual(headers['x-trailer'], 'value');
      }));
    }
    req.on('close', common.mustCall(() => {
      assert.strictEqual(req.rstCode, http2.constants.NGHTTP2_NO_ERROR);
      if (--remaining === 0) {
        client.close();
        server.close(common.mustCall(checkForbiddenStatuses));
      }
    }));
  }
}));

// Status codes that forbid a payload (204, 205, 304) still throw on HEAD
// requests, both for respondWithFile() and for respondWithFD().
function checkForbiddenStatuses() {
  const statuses = [204, 205, 304];
  const server = http2.createServer();
  server.on('stream', common.mustCall((stream) => {
    for (const status of statuses) {
      const headers = { ':status': status };
      for (const respond of [
        () => stream.respondWithFile(fname, headers),
        () => stream.respondWithFD(fd, headers),
      ]) {
        assert.throws(respond, {
          code: 'ERR_HTTP2_PAYLOAD_FORBIDDEN',
          message: `Responses with ${status} status must not have a payload`,
        });
      }
    }
    stream.respond({ ':status': 200 }, { endStream: true });
  }));
  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    const req = client.request({ ':method': 'HEAD' });
    req.on('response', common.mustCall());
    req.on('data', common.mustNotCall());
    req.on('close', common.mustCall(() => {
      // respondWithFD() must leave the caller's descriptor open.
      fs.closeSync(fd);
      client.close();
      server.close();
    }));
    req.end();
  }));
}

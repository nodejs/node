'use strict';

// Offsets and lengths that do not fit in 32 bits must not wrap around when
// statCheck is used.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const fixtures = require('../common/fixtures');
const http2 = require('http2');
const assert = require('assert');
const fs = require('fs');
const Countdown = require('../common/countdown');

const fname = fixtures.path('printA.js');
const data = fs.readFileSync(fname, 'utf8');
const fd = fs.openSync(fname, 'r');

const tests = {
  '/offset': { range: { offset: 2 ** 32 }, expected: '' },
  '/length': { range: { length: 2 ** 32 + 1 }, expected: data },
};
const paths = Object.keys(tests);

const server = http2.createServer();
server.on('stream', common.mustCall((stream, headers) => {
  stream.respondWithFD(fd, {}, {
    statCheck: common.mustCall(),
    ...tests[headers[':path']].range,
  });
}, paths.length));
server.on('close', common.mustCall(() => fs.closeSync(fd)));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  const countdown = new Countdown(paths.length, () => {
    client.close();
    server.close();
  });

  for (const path of paths) {
    const req = client.request({ ':path': path });
    req.setEncoding('utf8');
    let body = '';
    req.on('data', (chunk) => body += chunk);
    req.on('end', common.mustCall(() => {
      assert.strictEqual(body, tests[path].expected);
    }));
    req.on('close', common.mustCall(() => countdown.dec()));
  }
}));

// Flags: --expose-gc
'use strict';

// Regression test: a stream reset while the FileHandle read started by
// respondWithFD() is still queued or running in the thread pool must not free
// the read request that libuv still references.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

// Keep the thread pool busy so that the file reads stay in flight for a while.
// This has to be set before the thread pool is first used.
process.env.UV_THREADPOOL_SIZE = '1';

const crypto = require('crypto');
const fs = require('fs');
const http2 = require('http2');
const path = require('path');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const file = path.join(tmpdir.path, 'respondwithfd-reset.bin');
fs.writeFileSync(file, Buffer.alloc(1024 * 1024, 'a'));

const kRounds = 10;
const kStreams = 10;

const server = http2.createServer();
server.on('stream', (stream) => {
  stream.on('error', () => {});
  fs.open(file, 'r', (err, fd) => {
    if (err) return stream.destroy();
    stream.on('close', () => fs.close(fd, () => {}));
    if (stream.destroyed) return;
    try {
      stream.respondWithFD(fd, { ':status': 200 });
    } catch {
      // The stream was already closed.
    }
  });
});

server.listen(0, common.mustCall(() => {
  let round = 0;

  function next() {
    if (round++ === kRounds) {
      server.close();
      return;
    }

    const client = http2.connect(`http://localhost:${server.address().port}`);
    client.on('error', () => {});
    let pending = kStreams;
    for (let i = 0; i < kStreams; i++) {
      const req = client.request();
      req.on('error', () => {});
      req.on('close', () => {
        if (--pending === 0) client.close(next);
      });
      req.end();
      // Reset the stream, then collect the FileHandle while its read is still
      // waiting for the thread pool.
      setTimeout(() => {
        crypto.pbkdf2('a', 'b', 200000, 32, 'sha512', () => {});
        req.close(http2.constants.NGHTTP2_CANCEL);
        setTimeout(() => global.gc(), 1);
      }, 5 + i);
    }
  }

  next();
}));

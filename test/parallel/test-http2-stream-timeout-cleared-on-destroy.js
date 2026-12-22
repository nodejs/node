// Flags: --expose-internals
'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');
const { kTimeout } = require('internal/timers');

// A stream that is destroyed while it is still open must not keep its timer
// armed: the timer would retain the stream until it fires.

const server = http2.createServer();
server.on('stream', common.mustCall((stream) => {
  stream.on('error', () => {});
  stream.respond();
}));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  const req = client.request({ ':method': 'POST' });
  req.setTimeout(30_000, common.mustNotCall());
  const timer = req[kTimeout];

  req.on('response', common.mustCall(() => {
    assert.strictEqual(timer._destroyed, false);
    client.destroy();
  }));
  // The timer is cleared before 'aborted' is emitted, as a listener can throw.
  req.on('aborted', common.mustCall(() => {
    assert.strictEqual(timer._destroyed, true);
  }));
  req.on('close', common.mustCall(() => server.close()));
}));

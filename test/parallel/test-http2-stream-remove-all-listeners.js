'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

// Http2Stream counts its 'priority' and 'frameError' listeners per session.
// removeAllListeners() has to remove the same listeners as on any other
// EventEmitter, and must not affect the other streams of the session.

const server = http2.createServer();
server.on('stream', common.mustCall((stream) => {
  stream.respond();
  stream.end();
}));

server.listen(0, common.mustCall(() => {
  // Headers that are larger than this fail with a 'frameError'.
  const client = http2.connect(`http://localhost:${server.address().port}`, {
    maxSendHeaderBlockLength: 200,
  });
  client.on('error', () => {});

  const req = client.request();
  req.on('foo', common.mustNotCall());
  req.on('frameError', common.mustNotCall());
  req.removeAllListeners('foo');
  assert.strictEqual(req.listenerCount('foo'), 0);
  assert.strictEqual(req.listenerCount('frameError'), 1);

  req.on('foo', common.mustNotCall());
  req.removeAllListeners();
  assert.strictEqual(req.listenerCount('foo'), 0);
  assert.strictEqual(req.listenerCount('frameError'), 0);

  const failing = client.request({ 'x-large': 'a'.repeat(1000) });
  failing.on('error', common.mustCall());
  failing.on('frameError', common.mustCall((type, code) => {
    assert.strictEqual(code, http2.constants.NGHTTP2_FRAME_SIZE_ERROR);
  }));

  // With a 'removeListener' listener, the listeners are removed one by one.
  req.on('frameError', common.mustNotCall());
  req.on('removeListener', common.mustCall());
  req.removeAllListeners('frameError');
  assert.strictEqual(req.listenerCount('frameError'), 0);
  req.removeAllListeners('removeListener');

  failing.on('close', common.mustCall(() => {
    client.close();
    server.close();
  }));
}));

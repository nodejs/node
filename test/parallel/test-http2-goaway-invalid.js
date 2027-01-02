'use strict';

// goaway() must throw if nghttp2 would not send the frame.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

const kMaxLength = 16384 - 8;

function checkErrors(session, lastStreamID) {
  assert.throws(() => session.goaway(0, lastStreamID), {
    code: 'ERR_INVALID_ARG_VALUE',
  });
  assert.throws(() => session.goaway(0, 0, Buffer.alloc(kMaxLength + 1)), {
    code: 'ERR_OUT_OF_RANGE',
  });
  assert.throws(() => session.goaway(0, 0, new Uint16Array(kMaxLength / 2 + 1)), {
    code: 'ERR_OUT_OF_RANGE',
  });
}

const server = http2.createServer();
server.on('session', common.mustCall((session) => {
  checkErrors(session, 2);
  session.on('goaway', common.mustCall((code, lastStreamID, data) => {
    assert.strictEqual(data.length, kMaxLength);
    server.close();
  }));
}));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  // This must not depend on whether the client is connected.
  checkErrors(client, 1);
  client.on('connect', common.mustCall(() => {
    checkErrors(client, 2 ** 31 - 1);
    client.goaway(0, 2, Buffer.alloc(kMaxLength));
  }));
}));

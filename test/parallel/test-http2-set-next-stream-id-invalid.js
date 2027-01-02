'use strict';

// setNextStreamID() must throw if the identifier can not be used.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

const error = { code: 'ERR_INVALID_ARG_VALUE' };

const server = http2.createServer();
server.on('session', common.mustCall((session) => {
  assert.throws(() => session.setNextStreamID(3), error);
  session.setNextStreamID(4);
  assert.strictEqual(session.state.nextStreamID, 4);
}));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  client.on('connect', common.mustCall(() => {
    assert.throws(() => client.setNextStreamID(10), error);
    client.setNextStreamID(11);
    assert.throws(() => client.setNextStreamID(9), error);
    assert.throws(() => client.setNextStreamID(2 ** 31 + 1), error);
    assert.strictEqual(client.state.nextStreamID, 11);
  }));
  client.on('remoteSettings', common.mustCall(() => {
    client.close();
    server.close();
  }));
}));

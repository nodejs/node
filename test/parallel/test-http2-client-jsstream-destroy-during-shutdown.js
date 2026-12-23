'use strict';

// Destroying an HTTP/2 session while the underlying JS stream is in the middle
// of shutting down must not trigger an internal assertion.
// Refs: https://github.com/nodejs/node/issues/68558

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const { duplexPair } = require('stream');

const [ clientSide, serverSide ] = duplexPair();

const session = http2.connect('http://localhost', {
  createConnection: common.mustCall(() => clientSide),
});

session.on('error', common.mustNotCall());
session.on('close', common.mustCall(() => {
  assert.strictEqual(session.destroyed, true);
  assert.strictEqual(clientSide.destroyed, true);
}));

// Ending the server side makes the client side shut down its writable side.
// 'end' is emitted here before that shutdown request has completed.
serverSide.on('end', common.mustCall(() => session.destroy()));
serverSide.resume();
serverSide.end();

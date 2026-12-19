// Flags: --expose-internals
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { createConnection, createServer } = require('node:net');
const { internalBinding } = require('internal/test/binding');
const { TCP } = internalBinding('tcp_wrap');
const { UV_ECONNREFUSED, UV_ETIMEDOUT } = internalBinding('uv');

// When the last attempt fails while an earlier one is still pending, the
// pending attempt is left to complete: autoSelectFamilyAttemptTimeout only
// staggers the attempts, it is not a deadline for them.
const attemptTimeout = 10;
const slow = common.platformTimeout(attemptTimeout * 20);

const connect = TCP.prototype.connect;
TCP.prototype.connect = function(req, address, port) {
  if (address === '127.0.0.1') {
    // A healthy address that takes much longer than the attempt timeout.
    setTimeout(() => Reflect.apply(connect, this, [req, address, port]), slow);
  } else if (address === '10.0.0.1') {
    // An address that the operating system eventually gives up on.
    setTimeout(() => req.oncomplete(UV_ETIMEDOUT, this, req, false, false), slow);
  } else {
    setImmediate(() => req.oncomplete(UV_ECONNREFUSED, this, req, false, false));
  }
  return 0;
};

function lookup(addresses) {
  return common.mustCall((host, options, callback) => {
    process.nextTick(callback, null, addresses.map((address) => ({ address, family: 4 })));
  });
}

// The slow address still wins after the last address was refused.
{
  const server = createServer(common.mustCall((socket) => socket.end()));
  server.listen(0, '127.0.0.1', common.mustCall(() => {
    const connection = createConnection({
      host: 'example.org',
      port: server.address().port,
      lookup: lookup(['127.0.0.1', '10.0.0.2']),
      autoSelectFamily: true,
      autoSelectFamilyAttemptTimeout: attemptTimeout,
    });

    connection.on('connectionAttemptTimeout', common.mustCall((address) => {
      assert.strictEqual(address, '127.0.0.1');
    }));
    connection.on('connectionAttemptFailed', common.mustCall((address) => {
      assert.strictEqual(address, '10.0.0.2');
    }));
    connection.on('connect', common.mustCall(() => {
      assert.strictEqual(connection.remoteAddress, '127.0.0.1');
    }));
    connection.on('error', common.mustNotCall());
    connection.on('close', common.mustCall(() => server.close()));
  }));
}

// The connection fails once the pending attempt has failed as well. Errors are
// reported in attempt order.
{
  const connection = createConnection({
    host: 'example.org',
    port: 10,
    lookup: lookup(['10.0.0.1', '10.0.0.2']),
    autoSelectFamily: true,
    autoSelectFamilyAttemptTimeout: attemptTimeout,
  });

  const failed = [];
  connection.on('connectionAttemptTimeout', common.mustCall((address) => {
    assert.strictEqual(address, '10.0.0.1');
  }));
  connection.on('connectionAttemptFailed', common.mustCall((address) => {
    failed.push(address);
  }, 2));
  connection.on('connect', common.mustNotCall());
  connection.on('error', common.mustCall((error) => {
    assert.deepStrictEqual(failed, ['10.0.0.2', '10.0.0.1']);
    assert.strictEqual(error.constructor.name, 'AggregateError');
    assert.deepStrictEqual(error.errors.map((e) => [e.address, e.code]), [
      ['10.0.0.1', 'ETIMEDOUT'],
      ['10.0.0.2', 'ECONNREFUSED'],
    ]);
  }));
  connection.on('close', common.mustCall());
}

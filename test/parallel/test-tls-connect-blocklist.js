'use strict';

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const net = require('net');
const tls = require('tls');

const blockList = new net.BlockList();
blockList.addAddress('127.0.0.1');
blockList.addAddress('127.0.0.2');

function check(err) {
  assert.ok(err.code === 'ERR_IP_BLOCKED', err);
}

// Connect without calling dns.lookup
{
  const socket = tls.connect({
    port: 9999,
    host: '127.0.0.1',
    blockList,
  });
  socket.on('error', common.mustCall(check));
}

// Connect with single IP returned by dns.lookup
{
  const socket = tls.connect({
    port: 9999,
    host: 'localhost',
    blockList,
    lookup: function(_, __, cb) {
      cb(null, '127.0.0.1', 4);
    },
    autoSelectFamily: false,
  });

  socket.on('error', common.mustCall(check));
}

// Connect with autoSelectFamily and multiple IPs
{
  const socket = tls.connect({
    port: 9999,
    host: 'localhost',
    blockList,
    lookup: function(_, __, cb) {
      cb(null, [
        { address: '127.0.0.1', family: 4 },
        { address: '127.0.0.2', family: 4 },
      ]);
    },
    autoSelectFamily: true,
  });

  socket.on('error', common.mustCall(check));
}

// A blockList that does not list the target address does not block the
// connection attempt: it proceeds and fails with ECONNREFUSED instead.
{
  const otherBlockList = new net.BlockList();
  otherBlockList.addAddress('127.0.0.2');

  const socket = tls.connect({
    port: 9999,
    host: '127.0.0.1',
    blockList: otherBlockList,
  });

  socket.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ECONNREFUSED', err);
  }));
}

// An invalid blockList is rejected synchronously, as with net.Socket.
assert.throws(() => {
  tls.connect({ port: 9999, host: '127.0.0.1', blockList: {} });
}, { code: 'ERR_INVALID_ARG_TYPE' });

'use strict';

// Many addresses that all fail synchronously must not exhaust the call stack
// when autoSelectFamily is used.

const common = require('../common');
const assert = require('assert');
const net = require('net');

const kAddresses = 10000;

function lookupMany(last) {
  return common.mustCall((hostname, options, cb) => {
    const addresses = [];
    for (let i = 0; i < kAddresses; i++) {
      addresses.push({
        address: `10.${(i >> 16) & 255}.${(i >> 8) & 255}.${i & 255}`,
        family: 4,
      });
    }
    if (last) addresses.push({ address: last, family: 4 });
    process.nextTick(cb, null, addresses);
  });
}

function blockList() {
  const list = new net.BlockList();
  list.addSubnet('10.0.0.0', 8);
  return list;
}

// All addresses are blocked: the connection fails with an AggregateError.
{
  const failed = [];
  const socket = net.connect({
    host: 'example.org',
    port: 80,
    lookup: lookupMany(),
    autoSelectFamily: true,
    blockList: blockList(),
  });
  socket.on('connectionAttemptFailed', (address) => failed.push(address));
  socket.on('connect', common.mustNotCall());
  socket.on('error', common.mustCall((error) => {
    assert.strictEqual(error.name, 'AggregateError');
    assert.strictEqual(error.errors.length, kAddresses);
    assert.strictEqual(failed.length, kAddresses);
    for (const err of error.errors) {
      assert.strictEqual(err.code, 'ERR_IP_BLOCKED');
    }
  }));
}

// The last address is valid: the connection succeeds.
{
  const server = net.createServer(common.mustCall((socket) => socket.end()));
  server.listen(0, '127.0.0.1', common.mustCall(() => {
    let failed = 0;
    const socket = net.connect({
      host: 'example.org',
      port: server.address().port,
      lookup: lookupMany('127.0.0.1'),
      autoSelectFamily: true,
      blockList: blockList(),
    });
    socket.on('connectionAttemptFailed', () => failed++);
    socket.on('connect', common.mustCall(() => {
      assert.strictEqual(failed, kAddresses);
      assert.deepStrictEqual(socket.autoSelectFamilyAttemptedAddresses,
                             ['127.0.0.1:' + server.address().port]);
    }));
    socket.on('error', common.mustNotCall());

    // Wait for the server's EOF instead of closing before it accepts.
    socket.on('close', common.mustCall(() => server.close()));
  }));
}

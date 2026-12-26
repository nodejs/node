'use strict';

const common = require('../common');

// Tests that a dgram socket with a sendBlockList reports the usual error if a
// custom lookup function returns a string that is not an IP address.

const assert = require('assert');
const dgram = require('dgram');
const { BlockList } = require('net');

const sendBlockList = new BlockList();
sendBlockList.addAddress('127.0.0.1');

for (const method of ['send', 'connect']) {
  for (const [address, code] of [
    ['not an address', 'EINVAL'],
    ['127.0.0.1', 'ERR_IP_BLOCKED'],
  ]) {
    const socket = dgram.createSocket({
      type: 'udp4',
      sendBlockList,
      lookup(hostname, family, callback) {
        // The socket looks up the address to bind to with the same function.
        setImmediate(callback, null, hostname === 'host.example' ? address : hostname, 4);
      },
    });
    const callback = common.mustCall((err) => {
      assert.strictEqual(err.code, code);
      socket.close();
    });
    if (method === 'send')
      socket.send('message', 12345, 'host.example', callback);
    else
      socket.connect(12345, 'host.example', callback);
  }
}

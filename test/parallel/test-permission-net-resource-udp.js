// Flags: --permission-audit
'use strict';

const common = require('../common');
const { isMainThread } = require('worker_threads');

if (!isMainThread) {
  common.skip('This test only works on a main thread');
}

const assert = require('assert');
const dc = require('diagnostics_channel');
const dgram = require('dgram');

// Connecting a UDP socket and sending datagrams report the address and port
// of the peer.

const resources = [];
dc.subscribe('node:permission-model:net', ({ resource }) => {
  resources.push(resource);
});

const receiver = dgram.createSocket('udp4');
receiver.bind(0, '127.0.0.1', common.mustCall(() => {
  const { port } = receiver.address();
  const peer = `127.0.0.1:${port}`;
  const sender = dgram.createSocket('udp4');

  sender.bind(0, '127.0.0.1', common.mustCall(() => {
    resources.length = 0;
    sender.connect(port, '127.0.0.1', common.mustCall(() => {
      assert.deepStrictEqual(resources, [peer]);
      sender.send('a', common.mustSucceed(() => {
        assert.deepStrictEqual(resources, [peer, peer]);
        sender.disconnect();
        sender.send('a', port, '127.0.0.1', common.mustSucceed(() => {
          assert.deepStrictEqual(resources, [peer, peer, peer]);
          sender.close();
          receiver.close();
        }));
      }));
    }));
  }));
}));

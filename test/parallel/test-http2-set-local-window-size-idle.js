'use strict';

// setLocalWindowSize() must send the WINDOW_UPDATE frame even if nothing else
// happens on the session.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

// Must be larger than the default, or there is no WINDOW_UPDATE frame to send.
const kWindowSize = 2 ** 26;

const server = http2.createServer();
const sessionPromise = new Promise((resolve) => server.on('session', resolve));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  client.on('connect', common.mustCall(() => {
    // After this, there are no more frames to send on the session.
    client.ping(common.mustSucceed(async () => {
      const session = await sessionPromise;
      setTimeout(common.mustCall(() => {
        assert.notStrictEqual(client.state.remoteWindowSize, kWindowSize);
        session.setLocalWindowSize(kWindowSize);
        const interval = setInterval(() => {
          if (client.state.remoteWindowSize !== kWindowSize) return;
          clearInterval(interval);
          client.close();
          server.close();
        }, 10);
      }), common.platformTimeout(50));
    }));
  }));
}));

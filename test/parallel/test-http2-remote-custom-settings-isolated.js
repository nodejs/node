'use strict';

// The custom settings of one session must not affect which custom settings of
// the peer are reported by another session.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

const server = http2.createServer({ settings: { customSettings: { 1244: 7 } } });

server.listen(0, common.mustCall(() => {
  // Leaves the identifier of the custom setting in the shared buffer.
  http2.getPackedSettings({ customSettings: { 1244: 1 } });

  const client = http2.connect(`http://localhost:${server.address().port}`);
  client.on('connect', common.mustCall());
  client.on('remoteSettings', common.mustCall((settings) => {
    assert.strictEqual(settings.customSettings, undefined);
    client.close();
    server.close();
  }));
}));

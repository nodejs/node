'use strict';

// Servers must not send SETTINGS_ENABLE_PUSH with a value of 1. Clients close the
// connection if they do.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

for (const settings of [
  { enablePush: true, maxFrameSize: 20000 },
  { customSettings: { 2: 1 }, maxFrameSize: 20000 },
]) {
  const server = http2.createServer({ settings });
  server.on('stream', common.mustCall((stream) => {
    stream.session.settings({ enablePush: true }, common.mustSucceed(() => {
      stream.respond();
      stream.end();
    }));
  }));
  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    const req = client.request();
    req.on('response', common.mustCall(() => {
      assert.strictEqual(client.remoteSettings.maxFrameSize, 20000);
    }));
    req.on('close', common.mustCall(() => {
      client.close();
      server.close();
    }));
    req.resume();
  }));
}

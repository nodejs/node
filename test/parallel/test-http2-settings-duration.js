'use strict';

// The duration that is passed to the callback of settings() is the time until the
// settings were acknowledged.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

const server = http2.createServer();
server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  client.on('connect', common.mustCall(() => {
    const start = process.hrtime.bigint();
    client.settings({ maxFrameSize: 20000 }, common.mustSucceed((settings, duration) => {
      const elapsed = Number(process.hrtime.bigint() - start) / 1e6;
      assert.ok(duration > 0 && duration <= elapsed, `${duration} ${elapsed}`);
      client.close();
      server.close();
    }));
  }));
}));

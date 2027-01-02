'use strict';

// Settings that have a dedicated property must not be reported as custom
// settings as well.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

const server = http2.createServer({
  settings: { enableConnectProtocol: true, customSettings: { 1000: 1 } },
});

server.on('session', common.mustCall((session) => {
  session.on('localSettings', common.mustCall((settings) => {
    assert.strictEqual(settings.enableConnectProtocol, true);
    assert.deepStrictEqual(settings.customSettings, { 1000: 1 });
    session.close();
    server.close();
  }));
}));

server.listen(0, common.mustCall(() => {
  http2.connect(`http://localhost:${server.address().port}`);
}));

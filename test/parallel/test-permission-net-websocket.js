// Flags: --permission --allow-fs-read=*
'use strict';

const common = require('../common');
if (!common.hasCrypto) {
  common.skip('no crypto');
}

const assert = require('assert');
const dc = require('diagnostics_channel');

const wsUrl = 'ws://nodejs.org';

dc.subscribe('node:permission-model:net', common.mustCallAtLeast((msg) => {
  assert.strictEqual(msg.permission, 'Net');
  assert.strictEqual(msg.resource, 'nodejs.org');
}));

const ws = new WebSocket(wsUrl);

ws.addEventListener('open', common.mustNotCall('WebSocket connection should be blocked'));
// WebSocket implementation doesn't expose the Node.js specific errors
// so the denial is asserted through the diagnostics channel instead.
ws.addEventListener('error', common.mustCall());

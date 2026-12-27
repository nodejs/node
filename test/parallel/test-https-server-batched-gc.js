// Flags: --expose-gc
'use strict';
const common = require('../common');
if (!common.hasCrypto) common.skip('missing crypto');

const { gcUntil } = require('../common/gc');
const fixtures = require('../common/fixtures');
const https = require('https');

// A batched HTTPS server that was closed can be collected, along with its
// ALPNCallback.

common.expectWarning('ExperimentalWarning',
                     'https.createServer() batched option is an ' +
                     'experimental feature and might change at any time');

async function served() {
  const server = https.createServer({
    batched: true,
    key: fixtures.readKey('agent1-key.pem'),
    cert: fixtures.readKey('agent1-cert.pem'),
    ALPNCallback: common.mustCall(({ protocols }) => protocols[0]),
  }, common.mustCall((req, res) => res.end('ok')));
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  await new Promise((resolve) => {
    https.get({
      port: server.address().port,
      host: '127.0.0.1',
      agent: false,
      ALPNProtocols: ['http/1.1'],
      rejectUnauthorized: false,
    }, (res) => {
      res.resume();
      res.on('close', resolve);
    });
  });
  await new Promise((resolve) => server.close(resolve));
  return new WeakRef(server);
}

(async () => {
  const server = await served();
  await gcUntil('closed batched HTTPS server',
                () => server.deref() === undefined);
})().then(common.mustCall());

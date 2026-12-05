'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

// Test that --tls-groups sets tls.DEFAULT_ECDH_CURVE.

const { spawnSyncAndAssert } = require('../common/child_process');
const fixtures = require('../common/fixtures');

spawnSyncAndAssert(process.execPath, ['-p', 'tls.DEFAULT_ECDH_CURVE'], {
  stdout: 'auto',
  trim: true,
});

spawnSyncAndAssert(process.execPath,
                   ['--tls-groups=P-384:P-256', '-p', 'tls.DEFAULT_ECDH_CURVE'],
                   { stdout: 'P-384:P-256', trim: true });

if (!process.config.variables.node_without_node_options) {
  spawnSyncAndAssert(process.execPath, ['-p', 'tls.DEFAULT_ECDH_CURVE'], {
    env: { ...process.env, NODE_OPTIONS: '--tls-groups=P-384' },
  }, { stdout: 'P-384', trim: true });
}

// The option applies to servers and clients that do not set ecdhCurve.
const script = `
  const tls = require('tls');
  const server = tls.createServer({
    key: ${JSON.stringify(fixtures.readKey('agent2-key.pem', 'utf8'))},
    cert: ${JSON.stringify(fixtures.readKey('agent2-cert.pem', 'utf8'))},
  }, (conn) => conn.end());
  server.listen(0, () => {
    const client = tls.connect({
      port: server.address().port,
      rejectUnauthorized: false,
    }, () => {
      console.log(client.getEphemeralKeyInfo().name);
      client.end();
      server.close();
    });
  });
`;
spawnSyncAndAssert(process.execPath, ['--tls-groups=P-384', '-e', script], {
  stdout: 'secp384r1',
  trim: true,
});

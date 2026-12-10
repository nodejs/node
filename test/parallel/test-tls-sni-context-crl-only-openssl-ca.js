'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const { opensslCli } = require('../common/crypto');
if (!opensslCli)
  common.skip('node compiled without OpenSSL CLI');

// With --use-openssl-ca, an SNI context without a certificate that sets only
// `crl` must keep trusting CAs found in the OpenSSL certificate directory.

const assert = require('assert');
const fixtures = require('../common/fixtures');

if (process.argv[2] === 'child') {
  const tls = require('tls');
  const clients = {};
  for (const name of ['agent3', 'agent4']) {  // Issued by CA2, agent4 revoked.
    clients[name] = {
      key: fixtures.readKey(`${name}-key.pem`),
      cert: fixtures.readKey(`${name}-cert.pem`),
    };
  }

  const server = tls.createServer({
    key: fixtures.readKey('agent2-key.pem'),
    cert: fixtures.readKey('agent2-cert.pem'),
    requestCert: true,
    rejectUnauthorized: true,
  }, (socket) => socket.end(socket.getPeerCertificate().subject.CN));
  server.on('tlsClientError', () => {});
  server.addContext('crl.example', { crl: fixtures.readKey('ca2-crl.pem') });

  function connect(servername, client) {
    return new Promise((resolve) => {
      const socket = tls.connect({
        port: server.address().port,
        servername,
        ...clients[client],
        // Not the default trust store, whose lookups would load CA2 into it
        // while building the client certificate chain.
        ca: fixtures.readKey('ca1-cert.pem'),
        rejectUnauthorized: false,
      });
      let data = '';
      socket.setEncoding('utf8');
      socket.on('data', (chunk) => data += chunk);
      socket.on('error', () => {});
      socket.on('close', () => resolve(data));
    });
  }

  server.listen(0, common.mustCall(async () => {
    for (const [servername, client, accepted] of [
      // CA2 is not loaded from the directory before the first lookup.
      ['crl.example', 'agent3', true],
      ['crl.example', 'agent4', false],
      ['other.example', 'agent3', true],
      ['other.example', 'agent4', true],
    ]) {
      assert.strictEqual(await connect(servername, client),
                         accepted ? client : '', `${servername}: ${client}`);
    }
    server.close();
  }));
  return;
}

const { execFileSync } = require('child_process');
const fs = require('fs');
const path = require('path');
const { spawnSyncAndExitWithoutError } = require('../common/child_process');
const tmpdir = require('../common/tmpdir');

// Put CA2 in a hashed certificate directory, which OpenSSL reads on demand.
tmpdir.refresh();
const ca2 = fixtures.path('keys', 'ca2-cert.pem');
const hash = execFileSync(opensslCli, ['x509', '-hash', '-noout', '-in', ca2],
                          { encoding: 'utf8' }).trim();
fs.copyFileSync(ca2, path.join(tmpdir.path, `${hash}.0`));

spawnSyncAndExitWithoutError(
  process.execPath,
  ['--use-openssl-ca', __filename, 'child'],
  {
    env: {
      ...process.env,
      SSL_CERT_DIR: tmpdir.path,
      SSL_CERT_FILE: tmpdir.resolve('missing.pem'),
    },
  });

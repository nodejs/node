'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

// A context without a certificate that sets `crl` but no `ca` must add the CRL
// to the current trust store for client certificates, both when selected
// through SNI and when applied with setKeyCert().

const assert = require('assert');
const tls = require('tls');
const fixtures = require('../common/fixtures');

const serverCreds = {
  key: fixtures.readKey('agent2-key.pem'),
  cert: fixtures.readKey('agent2-cert.pem'),
};
const ca2 = fixtures.readKey('ca2-cert.pem');
const crl = fixtures.readKey('ca2-crl.pem');  // Revokes agent4.
const crlAgent3 = fixtures.readKey('ca2-crl-agent3.pem');  // Revokes agent3.
const clients = {};
for (const name of ['agent3', 'agent4', 'agent5']) {  // Issued by CA2.
  clients[name] = {
    key: fixtures.readKey(`${name}-key.pem`),
    cert: fixtures.readKey(`${name}-cert.pem`),
  };
}

function connect(port, servername, client, version) {
  return new Promise((resolve) => {
    const socket = tls.connect({
      port,
      servername,
      ...clients[client],
      rejectUnauthorized: false,
      ALPNProtocols: ['test'],
      minVersion: version,
      maxVersion: version,
    });
    let data = '';
    socket.setEncoding('utf8');
    socket.on('data', (chunk) => data += chunk);
    socket.on('error', () => {});
    socket.on('close', () => resolve(data));
  });
}

async function test(version, { name, options, context = () => ({ crl }),
                               expected, after }) {
  const sni = context();
  const server = tls.createServer({
    ...serverCreds,
    ca: ca2,
    requestCert: true,
    rejectUnauthorized: true,
    minVersion: version,
    maxVersion: version,
    ...options,
  }, (socket) => socket.end('ok'));
  server.on('tlsClientError', () => {});
  server.addContext('crl.example', sni);
  await new Promise((resolve) => server.listen(0, resolve));

  const { port } = server.address();
  for (const rounds of [expected, after]) {
    if (!rounds) continue;
    if (rounds === after)
      sni.context.addCRL(crlAgent3);
    for (const [servername, client, accepted] of rounds) {
      assert.strictEqual(await connect(port, servername, client, version),
                         accepted ? 'ok' : '',
                         `${version}, ${name}, ${servername}: ${client}`);
    }
  }
  server.close();
}

const cases = [
  // SNI context with only a CRL.
  { name: 'crl only', expected: [
    ['crl.example', 'agent3', true],
    ['crl.example', 'agent4', false],
    ['other.example', 'agent3', true],
    ['other.example', 'agent4', true],
  ] },
  // The default context has its own CRL, which is kept.
  { name: 'default crl', options: { crl: crlAgent3 },
    expected: [
      ['crl.example', 'agent3', false],
      ['crl.example', 'agent5', true],
      ['other.example', 'agent3', false],
      ['other.example', 'agent4', true],
    ] },
  // A CRL added to the SNI context after it was used is applied too.
  { name: 'crl added later', context: () => tls.createSecureContext({ crl }),
    expected: [
      ['crl.example', 'agent3', true],
      ['crl.example', 'agent4', false],
    ],
    after: [
      ['crl.example', 'agent3', false],
      ['crl.example', 'agent5', true],
      ['other.example', 'agent3', true],
    ] },
  // setKeyCert() with a context that only has a CRL.
  { name: 'setKeyCert crl', options: {
    ALPNCallback({ protocols }) {
      this.setKeyCert({ crl });
      return protocols[0];
    },
  },
    expected: [
      ['other.example', 'agent3', true],
      ['other.example', 'agent4', false],
    ] },
  // setKeyCert() still rejects a context without a certificate, ca or crl.
  { name: 'setKeyCert empty', options: {
    ALPNCallback: common.mustCall(function({ protocols }) {
      assert.throws(() => this.setKeyCert({}), { message: 'SetKeyCert' });
      return protocols[0];
    }, 2),
  },
    expected: [
      ['other.example', 'agent3', true],
    ] },
];

(async () => {
  for (const version of ['TLSv1.2', 'TLSv1.3']) {
    for (const c of cases)
      await test(version, c);
  }
})().then(common.mustCall());

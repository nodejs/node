'use strict';

// SNI host names are ASCII (RFC 6066). Every server rejects names with
// non-ASCII bytes, with or without SNI contexts or an SNICallback.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('node:assert');
const tls = require('node:tls');
const fixtures = require('../common/fixtures');

const defaultCreds = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
};
const sniCreds = {
  key: fixtures.readKey('agent2-key.pem'),
  cert: fixtures.readKey('agent2-cert.pem'),
};

function connect(server, servername, maxVersion) {
  return new Promise((resolve) => {
    let result;
    const socket = tls.connect({
      port: server.address().port,
      servername,
      maxVersion,
      rejectUnauthorized: false,
    });
    socket.on('secureConnect', () => {
      result = socket.getPeerCertificate().subject.CN;
    });
    socket.on('error', (err) => {
      result = err.code;
    });
    socket.on('close', () => resolve(result));
    socket.resume();
  });
}

const invalid = [
  'agent2\u3002example',   // Ideographic full stop.
  '\uff41gent2.example',   // Fullwidth letter.
  'ag\u00adent2.example',  // Soft hyphen.
  'b\u00fccher.example.',  // Non-ASCII letter and a trailing dot.
];

async function run({ options, setup, known }) {
  const accepted = [];
  let rejected = 0;
  const server = tls.createServer({ ...defaultCreds, ...options }, (socket) => {
    accepted.push(socket.servername);
    socket.end();
  });
  setup?.(server);
  server.on('tlsClientError', () => {
    rejected++;
  });
  await new Promise((resolve) => server.listen(0, resolve));

  const expected = [];
  for (const maxVersion of ['TLSv1.2', 'TLSv1.3']) {
    assert.strictEqual(await connect(server, 'AGENT2.example', maxVersion),
                       known);
    assert.strictEqual(await connect(server, 'xn--bcher-kva.example', maxVersion),
                       'agent1');
    // An unknown ASCII name still gets the default context.
    assert.strictEqual(await connect(server, 'unknown.example', maxVersion),
                       'agent1');
    expected.push('AGENT2.example', 'xn--bcher-kva.example', 'unknown.example');
    for (const servername of invalid) {
      assert.match(await connect(server, servername, maxVersion),
                   /^ERR_SSL_.*ILLEGAL_PARAMETER$/);
    }
  }
  assert.deepStrictEqual(accepted, expected);
  assert.strictEqual(rejected, 2 * invalid.length);
  server.close();
}

(async () => {
  // No SNI configuration at all.
  await run({ known: 'agent1' });

  await run({
    setup: (server) => server.addContext('agent2.example', sniCreds),
    known: 'agent2',
  });

  // The callback is never reached for a rejected name.
  const context = tls.createSecureContext(sniCreds);
  const asked = [];
  await run({
    options: {
      SNICallback(servername, cb) {
        asked.push(servername);
        cb(null, servername === 'AGENT2.example' ? context : undefined);
      },
    },
    known: 'agent2',
  });
  const valid = ['AGENT2.example', 'xn--bcher-kva.example', 'unknown.example'];
  assert.deepStrictEqual(asked, [...valid, ...valid]);
})().then(common.mustCall());

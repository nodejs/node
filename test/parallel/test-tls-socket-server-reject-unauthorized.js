'use strict';

// A TLSSocket created directly with `isServer: true` checks the client
// certificate in the same way as a socket of a tls.Server does. The result is
// reported in `authorized`, and a client that is not authorized is disconnected
// if `rejectUnauthorized` is set.

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('node:assert');
const { SSL_OP_NO_TICKET } = require('node:crypto').constants;
const { once } = require('node:events');
const net = require('node:net');
const { Duplex } = require('node:stream');
const tls = require('node:tls');
const fixtures = require('../common/fixtures');

async function test({ client, maxVersion, rejectUnauthorized, duplex }) {
  const result = { secure: false, server: '', client: '' };

  let socket;
  const server = net.createServer((raw) => {
    socket = new tls.TLSSocket(
      duplex ? Duplex.from({ readable: raw, writable: raw }) : raw,
      {
        isServer: true,
        server,
        key: fixtures.readKey('agent10-key.pem'),
        cert: fixtures.readKey('agent10-cert.pem'),
        ca: fixtures.readKey('ca2-cert.pem'),
        requestCert: true,
        rejectUnauthorized,
        secureOptions: SSL_OP_NO_TICKET,
      },
    );
    socket.on('secure', () => result.secure = true);
    socket.on('data', (data) => {
      result.server += data;
      socket.end();
    });
    // Held back until the handshake is over.
    socket.write('from server');
  });
  await once(server.listen(0), 'listening');

  const connection = tls.connect({
    port: server.address().port,
    key: fixtures.readKey(`${client}-key.pem`),
    cert: fixtures.readKey(`${client}-cert.pem`),
    rejectUnauthorized: false,
    maxVersion,
  });
  connection.on('error', () => {});
  connection.on('data', (data) => result.client += data);
  connection.write('from client');
  await new Promise((resolve) => connection.on('close', resolve));
  server.close();

  result.authorized = socket.authorized;
  result.authorizationError = socket.authorizationError;
  return result;
}

const served = { secure: true, server: 'from client', client: 'from server' };
const dropped = { secure: false, server: '', client: '' };
const trusted = { authorized: true, authorizationError: null };
const untrusted = {
  authorized: false,
  authorizationError: 'DEPTH_ZERO_SELF_SIGNED_CERT',
};

(async () => {
  for (const maxVersion of ['TLSv1.2', 'TLSv1.3']) {
    for (const duplex of [false, true]) {
      // The server trusts ca2: it issued agent3, while agent2 signed itself.
      for (const [client, rejectUnauthorized, expected] of [
        ['agent3', true, { ...served, ...trusted }],
        ['agent2', false, { ...served, ...untrusted }],
        ['agent2', true, { ...dropped, ...untrusted }],
      ]) {
        const options = { client, maxVersion, rejectUnauthorized, duplex };
        assert.deepStrictEqual({ options, ...await test(options) },
                               { options, ...expected });
      }
    }
  }
})().then(common.mustCall());

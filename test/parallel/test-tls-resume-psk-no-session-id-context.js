'use strict';

// A server with no session id context of its own - possible when creating a
// TLSSocket directly - can't tell which application a session belongs to. One
// that authenticates its peer with a PSK callback mustn't resume any, or a
// session from an application sharing its secure context (and so its ticket
// keys) would skip that application's PSK check. It gets a full handshake
// instead, which runs its own PSK callback.

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const { isBoringSSL } = require('../common/crypto');
const assert = require('node:assert');
const net = require('node:net');
const tls = require('node:tls');

const lowKey = Buffer.alloc(32, 0x11);
const highKey = Buffer.alloc(32, 0x22);
// A server name makes the TLS 1.3 ticket identity too long for an external PSK
// identity, so a ticket can only be used as a resumption.
const servername = `${'a'.repeat(63)}.shared.example`;

async function test(version, ciphers) {
  // The secure context, and so the ticket keys, is shared by both applications
  // that have their own PSK policy. It has no session id context.
  const secureContext = tls.createSecureContext({
    ciphers,
    minVersion: version,
    maxVersion: version,
  });
  const { promise: clientSession, resolve: onClientSession } =
    Promise.withResolvers();

  function listen(callback, waitForSession) {
    const observed = { calls: [], accepted: [] };
    const server = net.createServer((rawSocket) => {
      const socket = new tls.TLSSocket(rawSocket, {
        isServer: true,
        secureContext,
        pskCallback: (socket, identity) => {
          observed.calls.push(identity);
          return callback(identity);
        },
      });
      socket.on('error', () => {});
      socket.on('secure', async () => {
        observed.accepted.push(socket.isSessionReused());
        if (waitForSession) await clientSession;
        socket.end();
      });
    });
    server.observed = observed;
    return new Promise((resolve) => {
      server.listen(0, '127.0.0.1', () => resolve(server));
    });
  }

  function connect(server, session) {
    return new Promise((resolve) => {
      let issued;
      const socket = tls.connect({
        host: '127.0.0.1',
        port: server.address().port,
        servername,
        ciphers,
        minVersion: version,
        maxVersion: version,
        pskCallback: () => ({ identity: 'low', psk: lowKey }),
        session,
        rejectUnauthorized: false,
      });
      if (isBoringSSL) {
        socket.on('secureConnect', common.mustCall(() => {
          assert.strictEqual(socket.getTLSTicket(), undefined);
        }));
      }
      socket.once('session', (value) => {
        issued = value;
        onClientSession();
      });
      socket.on('error', () => {});
      socket.on('close', () => resolve(issued));
      socket.resume();
    });
  }

  const low = await listen((identity) => (identity === 'low' ? lowKey : null),
                           !isBoringSSL);
  const session = await connect(low);
  if (isBoringSSL) {
    // BoringSSL does not emit a client session without a ticket. Check
    // the full PSK handshake on both ends.
    assert.deepStrictEqual(low.observed.calls, ['low']);
    assert.deepStrictEqual(low.observed.accepted, [false]);
    low.close();
    return;
  }

  assert.ok(session, version);
  // This application rejects the low identity.
  const high = await listen((identity) => (identity === 'high' ? highKey : null),
                            false);

  // The ticket of the low application must not get into the high one, which
  // has to run its own PSK callback and reject the low identity.
  await connect(high, session);

  // We must see a 'low' call. We may also see a preceding call, because TLS 1.3
  // clients offer their ticket as a PSK identity too, which reaches here if its
  // random bytes (up to the first NUL) happen to be valid UTF-8.
  const { calls } = high.observed;
  assert.ok(calls.length === 1 || calls.length === 2, version);
  assert.strictEqual(calls.at(-1), 'low', version);

  assert.deepStrictEqual(high.observed.accepted, [], version);

  low.close();
  high.close();
}

(async () => {
  const tls12Cipher = isBoringSSL ? 'PSK-AES128-CBC-SHA' :
    'PSK-AES128-GCM-SHA256';
  await test('TLSv1.2', tls12Cipher);
  // BoringSSL requires TLS 1.2 for this certificate-less PSK handshake.
  if (!isBoringSSL) await test('TLSv1.3', 'TLS_AES_128_GCM_SHA256');
})().then(common.mustCall());

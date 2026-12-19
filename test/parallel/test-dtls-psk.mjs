// Flags: --experimental-dtls --no-warnings

// Test: pre-shared keys (RFC 4279).
//
// PSK is the usual way DTLS is deployed to constrained devices, which often
// have no certificate at all. RFC 7252 makes TLS_PSK_WITH_AES_128_CCM_8
// mandatory to implement for CoAP.

import { hasCrypto, mustCall, mustNotCall, skip } from '../common/index.mjs';
import { setTimeout } from 'node:timers/promises';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const dtls = await import('node:dtls');
const { connect, listen } = dtls;

const KEY = Buffer.from('0123456789abcdef');
const OTHER = Buffer.from('fedcba9876543210');
const HOST = '127.0.0.1';
const PSK_CIPHER = 'PSK-AES128-CCM8@SECLEVEL=0';
const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };
const VERSIONS = [V12, V13];

const readKey = (name) => fixtures.readKey(name).toString();

function open(endpoint, options) {
  return connect(HOST, endpoint.address.port, options);
}

// A map on the server, an identity on the client. No certificate anywhere.
for (const versions of VERSIONS) {
  const endpoint = listen(mustCall(), {
    psk: { 'device-42': KEY }, host: HOST, port: 0, ...versions,
  });

  const client = open(endpoint, {
    psk: { identity: 'device-42', key: KEY }, ...versions,
  });
  await client.opened;

  if (versions === V12) {
    // A PSK suite must actually have been negotiated -- the default cipher
    // list excludes PSK, so this also pins the implicit enabling below.
    assert.match(client.cipher.standardName, /_PSK_/);
  } else {
    // DTLS 1.3 suite names do not say how the peer authenticated; the
    // absence of a certificate does, and the key is bound to SHA-256.
    assert.strictEqual(client.peerCertificate, undefined);
    assert.match(client.cipher.standardName, /_SHA256$/);
  }
  assert.strictEqual(client.authorized, true);

  await client.close();
  await endpoint.close();
}

// A callback on either side, for keys that are looked up or derived rather
// than known up front. Under DTLS 1.3 the client offers its key in each
// ClientHello, so its callback is called twice: once for the first
// ClientHello and once for the one answering the HelloRetryRequest. The
// server's is called once a handshake: this server has no certificate, so
// it needs the key for the first ClientHello, and keeps the answer for the
// second.
for (const versions of VERSIONS) {
  const calls = versions === V13 ? 2 : 1;
  const endpoint = listen(() => {}, {
    psk: mustCall((identity) => {
      assert.strictEqual(identity, 'device-42');
      return KEY;
    }),
    host: HOST, port: 0, ...versions,
  });

  const client = open(endpoint, {
    psk: mustCall(() => ({ identity: 'device-42', key: KEY }), calls),
    ...versions,
  });
  await client.opened;
  if (versions === V12) {
    assert.match(client.cipher.standardName, /_PSK_/);
  } else {
    assert.strictEqual(client.peerCertificate, undefined);
  }

  await client.close();
  await endpoint.close();
}

// The map answers first; the callback is only reached on a miss. This is what
// keeps a map-only configuration from running JavaScript inside the
// handshake at all.
for (const versions of VERSIONS) {
  const endpoint = listen(() => {}, {
    psk: { 'in-map': KEY }, host: HOST, port: 0, ...versions,
  });
  const client = open(endpoint, {
    psk: { identity: 'in-map', key: KEY }, ...versions,
  });
  await client.opened;
  await client.close();
  await endpoint.close();
}

// The server side of a refused identity. A DTLS 1.2 server is asked for the
// key after the cookie exchange, so it has announced a session, which fails.
// A DTLS 1.3 server is asked about the first ClientHello, before the cookie
// exchange, and refuses it before there is a session to announce.
function onRefusedIdentity(versions) {
  if (versions === V13) return mustNotCall();
  return mustCall((session) => {
    session.onerror = mustCall((err) => {
      assert.match(err.message, /psk identity not found/);
    });
  });
}

// An identity the server does not know fails closed rather than negotiating
// with an empty key.
for (const versions of VERSIONS) {
  const endpoint = listen(onRefusedIdentity(versions), {
    psk: { 'known': KEY }, host: HOST, port: 0, ...versions,
  });

  const client = open(endpoint, {
    psk: { identity: 'unknown', key: KEY }, ...versions,
  });
  await assert.rejects(client.opened, { name: 'Error' });
  await assert.rejects(client.closed, { name: 'Error' });

  await endpoint.close();
}

// Under DTLS 1.2, the right identity with the wrong key does not fail -- it
// stalls.
//
// The identity only names the key, so the handshake proceeds and the two
// sides derive different secrets. The first record that fails authentication
// is then silently discarded rather than answered with an alert, because
// DTLS discards invalid records instead of replying to them (RFC 6347
// section 4.1.2.1). Neither peer is told anything, and both retransmit.
//
// Asserted rather than fixed: it is the protocol's behaviour, not this
// implementation's. What ends it is the handshake timeout, which is left at
// its default here and covered by test-dtls-handshake-timeout.mjs; the short
// wait below is only to observe the stall, not to wait one out.
{
  const serverSession = Promise.withResolvers();
  const endpoint = listen(mustCall(serverSession.resolve), {
    psk: { 'device-42': KEY }, host: HOST, port: 0, ...V12,
  });

  const client = open(endpoint, {
    psk: { identity: 'device-42', key: OTHER }, ...V12,
  });

  const stalled = Symbol('stalled');
  const outcome = await Promise.race([
    client.opened.then(() => 'opened', () => 'rejected'),
    setTimeout(200, stalled),
  ]);
  assert.strictEqual(outcome, stalled);

  // The server's side stalled too, and closing the endpoint tears it down
  // unopened.
  const session = await serverSession.promise;
  const torndown = assert.rejects(session.opened,
                                  /before the handshake completed/);
  client.destroy();
  await endpoint.close();
  await torndown;
  await session.closed;
}

// Under DTLS 1.3 it fails at once: the client's ClientHello carries a binder
// computed with its key, which the server checks before going further.
{
  const endpoint = listen(() => {}, {
    psk: { 'device-42': KEY }, host: HOST, port: 0, ...V13,
  });

  const client = open(endpoint, {
    psk: { identity: 'device-42', key: OTHER }, ...V13,
  });
  await assert.rejects(client.opened, /decrypt error/);
  await assert.rejects(client.closed, /decrypt error/);

  await endpoint.close();
}

// A callback returning nothing is a refusal, not an error.
for (const versions of VERSIONS) {
  const endpoint = listen(onRefusedIdentity(versions), {
    psk: mustCall(() => undefined), host: HOST, port: 0, ...versions,
  });

  const client = open(endpoint, {
    psk: { identity: 'anyone', key: KEY }, ...versions,
  });
  await assert.rejects(client.opened, { name: 'Error' });
  await assert.rejects(client.closed, { name: 'Error' });

  await endpoint.close();
}

// The cookie exchange still runs, so PSK is not a way around the address
// validation the endpoint's DoS protection depends on.
for (const versions of VERSIONS) {
  const endpoint = listen(() => {}, {
    psk: { 'device-42': KEY }, host: HOST, port: 0, ...versions,
  });

  const before = Number(endpoint.stats.packetsReceived);
  const client = open(endpoint, {
    psk: { identity: 'device-42', key: KEY }, ...versions,
  });
  await client.opened;
  const received = Number(endpoint.stats.packetsReceived) - before;

  assert.ok(received >= 2,
            `PSK handshake cost the server ${received} packets; fewer than ` +
            '2 means the cookie exchange was skipped');

  await client.close();
  await endpoint.close();
}

// An explicit cipher list wins, including the suite CoAP requires.
//
// TLS_PSK_WITH_AES_128_CCM_8 authenticates with a 64-bit tag, which OpenSSL
// refuses at security level 1 and above -- and Node's default is above it.
// Asking for it therefore needs @SECLEVEL=0, and asking without one does not
// report anything: the handshake stalls, because a DTLS peer with nothing to
// select discards rather than replies. Anyone implementing CoAP will meet
// this, so it is pinned here. It is a DTLS 1.2 suite, and the list has no
// DTLS 1.3 suite in it, so it only applies to DTLS 1.2.
{
  const ciphers = 'PSK-AES128-CCM8@SECLEVEL=0';
  const endpoint = listen(() => {}, {
    psk: { 'device-42': KEY }, ciphers, host: HOST, port: 0, ...V12,
  });

  const client = open(endpoint, {
    psk: { identity: 'device-42', key: KEY }, ciphers, ...V12,
  });
  await client.opened;
  assert.strictEqual(client.cipher.standardName,
                     'TLS_PSK_WITH_AES_128_CCM_8');

  await client.close();
  await endpoint.close();
}

// Without an explicit list a forward-secret suite is chosen. Plain PSK
// derives its keys from the shared secret alone, so anyone who later learns
// the key can decrypt recorded traffic. A DTLS 1.3 suite name does not say
// how the key was exchanged, so this is checked under DTLS 1.2.
{
  const endpoint = listen(() => {}, {
    psk: { 'device-42': KEY }, host: HOST, port: 0, ...V12,
  });

  const client = open(endpoint, {
    psk: { identity: 'device-42', key: KEY }, ...V12,
  });
  await client.opened;
  assert.match(client.cipher.standardName, /_(EC)?DHE_PSK_/);

  await client.close();
  await endpoint.close();
}

// A certificate still works alongside PSK, because DEFAULT stays on the end
// of the implicit cipher list. Under DTLS 1.3 this also pins that a server
// holding a certificate still chooses a suite the client's key can be used
// with; test-dtls-psk-hash.mjs covers that for both hashes.
for (const versions of VERSIONS) {
  const endpoint = listen(() => {}, {
    cert: readKey('agent1-cert.pem'),
    key: readKey('agent1-key.pem'),
    psk: { 'device-42': KEY },
    host: HOST, port: 0, ...versions,
  });

  const psk = open(endpoint, {
    psk: { identity: 'device-42', key: KEY }, ...versions,
  });
  await psk.opened;
  if (versions === V12) {
    assert.match(psk.cipher.standardName, /_PSK_/);
  }
  assert.strictEqual(psk.peerCertificate, undefined);
  await psk.close();

  const cert = open(endpoint, { rejectUnauthorized: false, ...versions });
  await cert.opened;
  if (versions === V12) {
    assert.doesNotMatch(cert.cipher.standardName, /_PSK_/);
  }
  assert.ok(cert.peerCertificate);
  await cert.close();

  await endpoint.close();
}

// The identity hint is a server-side courtesy (RFC 4279 section 5.2) and
// reaches the client's callback. DTLS 1.3 has no identity hint: the client
// offers its key before the server has sent anything, so the callback is
// called without one, for each ClientHello.
for (const [versions, hint, calls] of [
  [V12, 'example.com', 1],
  [V13, undefined, 2],
]) {
  const endpoint = listen(() => {}, {
    psk: { 'device-42': KEY },
    pskIdentityHint: 'example.com',
    host: HOST, port: 0, ...versions,
  });

  const client = open(endpoint, {
    psk: mustCall((received) => {
      assert.strictEqual(received, hint);
      return { identity: 'device-42', key: KEY };
    }, calls),
    ...versions,
  });
  await client.opened;

  await client.close();
  await endpoint.close();
}

// A callback that throws fails that handshake and reports the error on the
// session. It must not reach the process as an uncaughtException: one bad
// callback should not take a server down.
{
  const versions = V12;
  process.on('uncaughtException', mustNotCall());

  const thrown = new Error('from the psk callback');
  const seen = Promise.withResolvers();

  const endpoint = listen((session) => {
    session.onerror = (err) => seen.resolve(err);
  }, {
    psk: () => { throw thrown; },
    host: HOST, port: 0, ...versions,
  });

  const client = open(endpoint, {
    psk: { identity: 'device-42', key: KEY }, ...versions,
  });
  await assert.rejects(client.opened, { name: 'Error' });
  await assert.rejects(client.closed, { name: 'Error' });

  // The user's own error, not something wrapped around it.
  assert.strictEqual(await seen.promise, thrown);

  await endpoint.close();
  process.removeAllListeners('uncaughtException');
}

// Under DTLS 1.3 the server's callback is first asked about the ClientHello
// that precedes the cookie exchange, and a throw there fails a handshake
// that has no session yet. The error is reported on the endpoint instead,
// as thrown; the client is refused, the process is not taken down, and the
// endpoint goes on serving.
{
  process.on('uncaughtException', mustNotCall());

  const thrown = new Error('from the psk callback');
  // Called once, for the connection that works.
  const endpoint = listen(mustCall(), {
    psk: (identity) => {
      if (identity === 'throws') throw thrown;
      return KEY;
    },
    host: HOST, port: 0, ...V13,
  });
  const reported = Promise.withResolvers();
  endpoint.onerror = mustCall((err) => reported.resolve(err));

  const failing = open(endpoint, {
    psk: { identity: 'throws', key: KEY }, ...V13,
  });
  await assert.rejects(failing.opened, { name: 'Error' });
  await assert.rejects(failing.closed, { name: 'Error' });
  assert.strictEqual(await reported.promise, thrown);

  const working = open(endpoint, {
    psk: { identity: 'device-42', key: KEY }, ...V13,
  });
  await working.opened;
  await working.close();

  await endpoint.close();
  process.removeAllListeners('uncaughtException');
}

// Validation.
{
  const port = 0;

  // A server map must have entries, and they must be non-empty buffers.
  assert.throws(() => listen(() => {}, { psk: {}, host: HOST, port }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => listen(() => {}, {
    psk: { 'a': Buffer.alloc(0) }, host: HOST, port,
  }), { code: 'ERR_INVALID_ARG_VALUE' });
  for (const value of ['string', 42, null]) {
    assert.throws(() => listen(() => {}, {
      psk: { 'a': value }, host: HOST, port,
    }), { code: 'ERR_INVALID_ARG_TYPE' });
  }

  // A client needs both halves.
  assert.throws(() => connect(HOST, 1234, { psk: { key: KEY } }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => connect(HOST, 1234, { psk: { identity: 'a' } }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => connect(HOST, 1234, {
    psk: { identity: 'a', key: Buffer.alloc(0) },
  }), { code: 'ERR_INVALID_ARG_VALUE' });

  // The hint is a server-side notion.
  assert.throws(() => connect(HOST, 1234, {
    psk: { identity: 'a', key: KEY }, pskIdentityHint: 'nope',
  }), { code: 'ERR_INVALID_ARG_VALUE' });

  for (const value of [42, 'string', null]) {
    assert.throws(() => listen(() => {}, { psk: value, host: HOST, port }),
                  { code: /^ERR_INVALID_ARG_(TYPE|VALUE)$/ });
  }
}

// A PSK-only server needs no certificate, but one without either is still an
// error rather than a server that can never complete a handshake.
{
  assert.throws(() => listen(() => {}, { host: HOST, port: 0 }),
                { code: 'ERR_MISSING_ARGS' });
}

// The server side of a client whose psk callback fails. A DTLS 1.2 client is
// asked for its key once the server's first flight arrives, by when the
// server has announced a session; the client's failure reaches that session
// as a handshake_failure alert, which is waited for so that the session is
// not torn down by closing the server instead. A DTLS 1.3 client offers its
// key in its first ClientHello, so it fails before the server sees anything.
const serverFailures = [];
function onClientCallbackFailure(versions, count) {
  if (versions === V13) return mustNotCall();
  return mustCall((session) => {
    const failed = Promise.withResolvers();
    serverFailures.push(failed.promise);
    session.onerror = mustCall((err) => {
      assert.match(err.message, /alert handshake failure/);
      failed.resolve();
    });
  }, count);
}

// A client callback may return an object whose properties are accessors, or a
// Proxy. Reading identity and key therefore runs user code that can throw,
// inside the binding, inside the handshake.
//
// That exception used to be caught and then dropped: the binding returned
// without reporting it, so the caller saw an opaque SSL error instead of what
// it threw, and the TryCatch was left to unwind with the exception still
// caught on the way back into OpenSSL.
for (const versions of VERSIONS) {
  const server = listen(onClientCallbackFailure(versions, 3), {
    host: HOST, port: 0, psk: { 'id-1': KEY }, ...versions,
  });

  for (const build of [
    () => ({ get identity() { throw new Error('identity getter threw'); },
             key: KEY }),
    () => ({ identity: 'id-1',
             get key() { throw new Error('key getter threw'); } }),
    () => new Proxy({ identity: 'id-1', key: KEY }, {
      get() { throw new Error('proxy trap threw'); },
    }),
  ]) {
    const expected = (() => {
      try {
        const o = build();
        return (o.identity, o.key, undefined);
      } catch (e) {
        return e.message;
      }
    })();

    const client = connect(HOST, server.address.port, {
      psk: build, ...versions,
    });

    // A DTLS 1.2 client is asked for its key once the server's first flight
    // arrives. A DTLS 1.3 client offers its key in its first ClientHello,
    // which is built on the tick after connect() returns, so an onerror set
    // here hears of the error under either version.
    const seen = Promise.withResolvers();
    client.onerror = (error) => seen.resolve(error);

    const error = await seen.promise;
    // The caller's own error, not "error:0A0000DF:SSL routines".
    assert.strictEqual(error.message, expected);

    await assert.rejects(client.opened, { message: expected });
    await assert.rejects(client.closed, { message: expected });
  }

  await Promise.all(serverFailures);
  await server.close();
}

// Pre-shared keys keep working on a server that also serves SNI identities.
//
// The PSK callbacks have no argument of their own, so they recover their
// context from the SSL's ex_data. That used to be read through
// SSL_get_SSL_CTX(), which SNI reassigns: selecting any identity -- including
// the '*' fallback, so this needed no servername at all -- pointed the lookup
// at a context with no PSK configuration and every PSK handshake failed.
for (const versions of VERSIONS) {
  const cert = fixtures.readKey('agent1-cert.pem').toString();
  const key = fixtures.readKey('agent1-key.pem').toString();
  const identity = { cert, key };

  const server = listen(() => {}, {
    host: HOST,
    port: 0,
    cert,
    key,
    psk: { 'id-1': KEY },
    sni: { 'a.example': identity, '*': identity },
    ...versions,
  });

  for (const servername of [undefined, 'a.example', 'unmatched.example']) {
    const client = connect(HOST, server.address.port, {
      psk: { identity: 'id-1', key: KEY },
      servername,
      ...versions,
    });
    await client.opened;
    await client.close();
  }

  await server.close();
}

// Which identity SNI selected does not change which keys are accepted. The
// callbacks are installed on the connection by SSL_new(), before any name is
// known, and SSL_set_SSL_CTX() does not replace them -- so they stay the
// endpoint's, and a PSK configured on an SNI identity is never consulted.
for (const versions of VERSIONS) {
  const cert = fixtures.readKey('agent1-cert.pem').toString();
  const key = fixtures.readKey('agent1-key.pem').toString();
  const other = Buffer.from('fedcba9876543210');

  // The first session is the accepted one. The refused one fails: under
  // DTLS 1.2 on the server's own PSK lookup, and under DTLS 1.3, where the
  // server falls back to its certificate, on the alert from a client that
  // cannot verify it. That alert is waited for, so that the session is not
  // torn down by closing the server instead.
  const refusedOnServer = Promise.withResolvers();
  let sessions = 0;
  const server = listen(mustCall((session) => {
    if (++sessions === 1) return;
    session.onerror = mustCall((err) => {
      assert.match(err.message, versions === V12 ?
        /psk identity not found/ : /alert unknown ca/);
      refusedOnServer.resolve();
    });
  }, 2), {
    host: HOST,
    port: 0,
    cert,
    key,
    psk: { 'endpoint-id': KEY },
    sni: { 'a.example': { cert, key, psk: { 'sni-id': other } } },
    ...versions,
  });

  const accepted = connect(HOST, server.address.port, {
    psk: { identity: 'endpoint-id', key: KEY },
    servername: 'a.example',
    ...versions,
  });
  await accepted.opened;
  await accepted.close();

  const refused = connect(HOST, server.address.port, {
    psk: { identity: 'sni-id', key: other },
    servername: 'a.example',
    ...versions,
  });
  await assert.rejects(refused.opened, { name: 'Error' });
  await assert.rejects(refused.closed, { name: 'Error' });

  await refusedOnServer.promise;
  await server.close();
}

// A psk callback that gives back something unusable says so.
//
// Returning 0 is how OpenSSL is told there is no PSK, and it was also what
// every one of these took, so a mistake in the callback arrived as
// "error:0A0000DF:SSL routines::psk identity not found" -- the same string
// for all of them, naming nothing the caller had done.
for (const [versions, ciphers] of [[V12, PSK_CIPHER], [V13, undefined]]) {
  const server = listen(onClientCallbackFailure(versions, 6), {
    psk: () => ({ key: KEY }),
    pskIdentityHint: 'hint',
    host: HOST,
    port: 0,
    ciphers,
    ...versions,
  });

  const cases = [
    [() => 42, /must return an object/],
    [() => ({ key: KEY }), /string 'identity'/],
    [() => ({ identity: 7, key: KEY }), /string 'identity'/],
    [() => ({ identity: 'a', key: 'not a view' }), /string 'identity'/],
    [() => ({ identity: 'x'.repeat(9000), key: KEY }), /identity is too long/],
    [() => ({ identity: 'a', key: Buffer.alloc(9000) }), /key is too long/],
  ];

  for (const [psk, expected] of cases) {
    const session = connect(HOST, server.address.port, {
      psk,
      ciphers,
      handshakeTimeout: 5000,
      ...versions,
    });
    const error = await session.opened.then(() => null, (e) => e);
    assert.ok(error, 'the handshake should not have completed');
    assert.match(error.message, expected);
    // Not the opaque OpenSSL failure these all used to produce.
    assert.doesNotMatch(error.message, /psk identity not found/);
    await assert.rejects(session.closed, (e) => e === error);
    session.destroy();
  }

  await Promise.all(serverFailures);
  await server.close();
}

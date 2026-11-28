// Flags: --experimental-dtls --no-warnings

// Test: server-side SNI, the `sni` option on listen().
//
// An endpoint could report session.servername but not act on it, so one port
// could only ever present one certificate. This follows the QUIC model: a
// declarative map of host name to identity, resolved in C++ during the
// handshake. Nothing calls into JavaScript mid-handshake, so the handshake is
// never suspended -- which matters more here than it does for TLS, because a
// suspended DTLS handshake keeps retransmitting.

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
const { connect, createSecureContext, listen } = dtls;

const key = (name) => fixtures.readKey(name).toString();

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// Bounded, so a regression fails with something readable rather than hanging
// until the runner gives up.
async function within(promise, what, ms = 5000) {
  const late = Symbol('late');
  const result = await Promise.race([promise, setTimeout(ms, late, { ref: false })]);
  assert.notStrictEqual(result, late,
                        `${what} did not happen within ${ms}ms`);
  return result;
}

const agent1Cert = key('agent1-cert.pem');
const agent1Key = key('agent1-key.pem');
// A second identity with a different subject, to tell them apart.
const localhostCert = key('leaf-from-intermediate-cert.pem');
const localhostKey = key('leaf-from-intermediate-key.pem');

// An onsession listener for an endpoint expected to announce `total`
// sessions, of which those numbered (from 1) in `failing` fail with an error
// matching `expected`. failed() waits for those failures, so that a case can
// let them arrive before closing the endpoint.
function expectSessions(total, failing = [], expected) {
  const failures = [];
  let count = 0;
  const onsession = mustCall((session) => {
    if (!failing.includes(++count)) return;
    const failed = Promise.withResolvers();
    failures.push(failed.promise);
    session.onerror = mustCall((err) => {
      assert.match(err.message, expected);
      failed.resolve();
    });
  }, total);
  return { onsession, failed: () => Promise.all(failures) };
}

// A name the map refuses fails the server's session under DTLS 1.2, where
// the session is announced once the cookie verifies, before SNI selection
// runs. A DTLS 1.3 server processes the first ClientHello in full to produce
// the HelloRetryRequest, so the name is refused then, before the cookie
// exchange and before there is a session to announce.
function refusedName(versions) {
  return versions === V12 ?
    expectSessions(1, [1], /callback failed/) : expectSessions(0);
}

function servedCommonName(session) {
  return String(session.peerX509Certificate.subject)
    .split('\n').find((line) => line.startsWith('CN='));
}

// The name selects the certificate, and values may be either an options bag
// or a DTLSSecureContext.
for (const versions of [V12, V13]) {
  const endpoint = listen(() => {}, {
    cert: agent1Cert,
    key: agent1Key,
    host: '127.0.0.1',
    port: 0,
    sni: {
      'agent1': { cert: agent1Cert, key: agent1Key },
      'localhost': createSecureContext({
        cert: localhostCert, key: localhostKey, isServer: true,
      }),
      '*': { cert: agent1Cert, key: agent1Key },
    },
    ...versions,
  });

  for (const [servername, expected] of [
    ['agent1', 'CN=agent1'],
    ['localhost', 'CN=localhost'],
    ['no.such.host', 'CN=agent1'],   // Falls to the wildcard.
  ]) {
    const client = connect('127.0.0.1', endpoint.address.port, {
      servername, rejectUnauthorized: false,
      ...versions,
    });
    await client.opened;
    assert.strictEqual(servedCommonName(client), expected);
    await client.close();
  }

  await endpoint.close();
}

// Without a wildcard, an unmatched name is refused rather than falling back
// to the endpoint's own certificate.
for (const versions of [V12, V13]) {
  // Under DTLS 1.2 the session reaches onsession before SNI selection runs
  // -- the server builds it once DTLSv1_listen() has validated the cookie,
  // and only then drives the handshake that consults the map. So a refused
  // name still surfaces a session here, which then fails, exactly as any
  // other handshake failure does. See refusedName() for DTLS 1.3.
  const { onsession, failed } = refusedName(versions);
  const endpoint = listen(onsession, {
    cert: agent1Cert,
    key: agent1Key,
    host: '127.0.0.1',
    port: 0,
    sni: { 'agent1': { cert: agent1Cert, key: agent1Key } },
    ...versions,
  });

  const client = connect('127.0.0.1', endpoint.address.port, {
    servername: 'not.configured', rejectUnauthorized: false,
    ...versions,
  });

  await assert.rejects(client.opened, (err) => {
    assert.match(err.message, /unrecognized[ _]name/);
    return true;
  });
  await assert.rejects(client.closed, /unrecognized[ _]name/);

  await failed();
  await endpoint.close();
}

// A client that sends no SNI at all also lands on the wildcard, and is
// refused when there is none.
for (const versions of [V12, V13]) {
  const withWildcard = listen(() => {}, {
    cert: agent1Cert, key: agent1Key, host: '127.0.0.1', port: 0,
    sni: { '*': { cert: agent1Cert, key: agent1Key } },
    ...versions,
  });

  // servername: '' disables the extension entirely.
  const ok = connect('127.0.0.1', withWildcard.address.port, {
    servername: '', rejectUnauthorized: false,
    ...versions,
  });
  await ok.opened;
  assert.strictEqual(servedCommonName(ok), 'CN=agent1');
  await ok.close();
  await withWildcard.close();

  const refusal = refusedName(versions);
  const withoutWildcard = listen(refusal.onsession, {
    cert: agent1Cert, key: agent1Key, host: '127.0.0.1', port: 0,
    sni: { 'agent1': { cert: agent1Cert, key: agent1Key } },
    ...versions,
  });

  const refused = connect('127.0.0.1', withoutWildcard.address.port, {
    servername: '', rejectUnauthorized: false,
    ...versions,
  });
  await assert.rejects(refused.opened, { name: 'Error' });
  await assert.rejects(refused.closed, { name: 'Error' });
  await refusal.failed();
  await withoutWildcard.close();
}

// Verification follows the selected identity. SSL_set_SSL_CTX() reassigns
// ssl->ctx and the verify store is read through it, so an identity that
// trusts only ca2 rejects a client presenting a ca1 certificate even though
// the endpoint itself trusts ca1.
for (const versions of [V12, V13]) {
  // The second of the three sessions is the one the server rejects.
  const { onsession, failed } =
    expectSessions(3, [2], /certificate verify failed/);
  const endpoint = listen(onsession, {
    cert: agent1Cert,
    key: agent1Key,
    ca: [key('ca1-cert.pem')],
    requestCert: true,
    rejectUnauthorized: true,
    host: '127.0.0.1',
    port: 0,
    sni: {
      '*': {
        cert: agent1Cert, key: agent1Key, ca: [key('ca1-cert.pem')],
      },
      'ca2-only': {
        cert: agent1Cert, key: agent1Key, ca: [key('ca2-cert.pem')],
      },
    },
    ...versions,
  });

  // ca1 client against the ca1 identity: accepted.
  const accepted = connect('127.0.0.1', endpoint.address.port, {
    servername: 'anything',
    cert: agent1Cert, key: agent1Key,
    rejectUnauthorized: false,
    ...versions,
  });
  await accepted.opened;
  await accepted.close();

  // The same client against the ca2-only identity: rejected.
  const rejected = connect('127.0.0.1', endpoint.address.port, {
    servername: 'ca2-only',
    cert: agent1Cert, key: agent1Key,
    rejectUnauthorized: false,
    ...versions,
  });
  await assert.rejects(rejected.opened, { name: 'Error' });
  await assert.rejects(rejected.closed, { name: 'Error' });

  // A ca2 client against the ca2-only identity: accepted.
  const other = connect('127.0.0.1', endpoint.address.port, {
    servername: 'ca2-only',
    cert: key('agent3-cert.pem'), key: key('agent3-key.pem'),
    rejectUnauthorized: false,
    ...versions,
  });
  await other.opened;
  await other.close();

  await failed();
  await endpoint.close();
}

// Validation.
{
  const base = { cert: agent1Cert, key: agent1Key, host: '127.0.0.1', port: 0 };

  assert.throws(() => listen(mustNotCall(), { ...base, sni: {} }),
                { code: 'ERR_INVALID_ARG_VALUE' });

  for (const sni of ['x', 42, null]) {
    assert.throws(() => listen(mustNotCall(), { ...base, sni }),
                  { code: 'ERR_INVALID_ARG_TYPE' });
  }

  for (const entry of ['x', 42, null]) {
    assert.throws(() => listen(mustNotCall(), {
      ...base, sni: { 'a.example': entry },
    }), { code: 'ERR_INVALID_ARG_TYPE' });
  }

  // A client context cannot serve as an identity.
  assert.throws(() => listen(mustNotCall(), {
    ...base,
    sni: { 'a.example': createSecureContext({ ca: [key('ca1-cert.pem')] }) },
  }), { code: 'ERR_INVALID_ARG_VALUE' });
}

// A callback may be given instead of a map, for identities that are chosen
// rather than enumerated. It returns the same two things a map entry holds.
for (const versions of [V12, V13]) {
  const prepared = createSecureContext({
    cert: localhostCert, key: localhostKey, isServer: true,
  });

  const seen = [];
  // Two accepted names and the refused one. Unlike the map, the callback is
  // not run for a peer that has not completed the cookie exchange, so under
  // DTLS 1.3 too the refusal comes after the session has been announced.
  const { onsession, failed } = expectSessions(3, [3], /callback failed/);
  const endpoint = listen(onsession, {
    cert: agent1Cert,
    key: agent1Key,
    host: '127.0.0.1',
    port: 0,
    sni: (servername) => {
      seen.push(servername);
      if (servername === 'localhost') return prepared;
      if (servername === 'agent1') return { cert: agent1Cert, key: agent1Key };
      return undefined;
    },
    ...versions,
  });

  for (const [servername, expected] of [
    ['agent1', 'CN=agent1'],            // An options bag.
    ['localhost', 'CN=localhost'],      // A prepared context.
  ]) {
    const client = connect('127.0.0.1', endpoint.address.port, {
      rejectUnauthorized: false, servername,
      ...versions,
    });
    await client.opened;
    assert.strictEqual(servedCommonName(client), expected);
    await client.close();
  }

  // Declining is how a callback says a name is not served. It is refused the
  // same way an unmatched map with no wildcard is, rather than quietly
  // falling back to the endpoint's own certificate.
  const refused = connect('127.0.0.1', endpoint.address.port, {
    rejectUnauthorized: false, servername: 'no.such.host',
    ...versions,
  });
  await assert.rejects(refused.opened, { name: 'Error' });
  await assert.rejects(refused.closed, { name: 'Error' });

  assert.deepStrictEqual(seen, ['agent1', 'localhost', 'no.such.host']);

  await failed();
  await endpoint.close();
}

// A client that sends no SNI extension still reaches the callback, and is
// told the name is absent rather than given an empty string it could not
// tell apart from one.
for (const versions of [V12, V13]) {
  const seen = [];
  const endpoint = listen(() => {}, {
    cert: agent1Cert,
    key: agent1Key,
    host: '127.0.0.1',
    port: 0,
    sni: (servername) => {
      seen.push(servername);
      return { cert: agent1Cert, key: agent1Key };
    },
    ...versions,
  });

  const client = connect('127.0.0.1', endpoint.address.port, {
    rejectUnauthorized: false,
    ...versions,
  });
  await client.opened;
  assert.deepStrictEqual(seen, [undefined]);

  await client.close();
  await endpoint.close();
}

// A context the callback built is kept alive for as long as the session
// needs it. Nothing else holds it: SSL_set_SSL_CTX() references the SSL_CTX
// and not the object wrapping it, and a callback later in the handshake
// resolves its configuration through the switched ctx and so lands on this
// context rather than the endpoint's.
//
// This exercises the path under garbage collection, but does not reliably
// fail without the retaining reference -- whether the object is collected
// inside the handshake is not something the test can force. It is here to
// exercise callback-built contexts, not as proof of the retention.
for (const versions of [V12, V13]) {
  const endpoint = listen(() => {}, {
    cert: agent1Cert,
    key: agent1Key,
    host: '127.0.0.1',
    port: 0,
    // A fresh context every time, deliberately: none of them is reachable
    // from JavaScript once the callback returns.
    sni: () => ({ cert: localhostCert, key: localhostKey }),
    ...versions,
  });

  for (let i = 0; i < 12; i++) {
    const client = connect('127.0.0.1', endpoint.address.port, {
      rejectUnauthorized: false, servername: `host-${i}.example`,
      ...versions,
    });
    await client.opened;
    assert.strictEqual(servedCommonName(client), 'CN=localhost');
    globalThis.gc?.();
    await client.close();
  }

  await endpoint.close();
}

// An exception from the callback fails that handshake and is reported to the
// session, like any other handshake failure. It must not reach the process as
// an uncaught exception.
for (const versions of [V12, V13]) {
  process.on('uncaughtException', mustNotCall());

  const thrown = new Error('from the sni callback');
  const seen = Promise.withResolvers();

  const endpoint = listen((session) => {
    session.onerror = (err) => seen.resolve(err);
  }, {
    cert: agent1Cert,
    key: agent1Key,
    host: '127.0.0.1',
    port: 0,
    sni: () => { throw thrown; },
    ...versions,
  });

  const client = connect('127.0.0.1', endpoint.address.port, {
    rejectUnauthorized: false, servername: 'anything',
    ...versions,
  });
  await assert.rejects(client.opened, { name: 'Error' });
  await assert.rejects(client.closed, { name: 'Error' });

  // The user's own error, not something wrapped around it.
  assert.strictEqual(await within(seen.promise, 'the session error'), thrown);

  await endpoint.close();
  process.removeAllListeners('uncaughtException');
}

// Validation of what a callback returns, which is checked the same way a map
// entry is.
for (const versions of [V12, V13]) {
  const clientContext = createSecureContext({
    cert: agent1Cert, key: agent1Key,
  });

  for (const [returned, code] of [
    [clientContext, 'ERR_INVALID_ARG_VALUE'],  // Built for a client.
    ['a string', 'ERR_INVALID_ARG_TYPE'],
    [42, 'ERR_INVALID_ARG_TYPE'],
  ]) {
    const failed = Promise.withResolvers();
    const endpoint = listen((session) => {
      session.onerror = (err) => failed.resolve(err);
    }, {
      cert: agent1Cert,
      key: agent1Key,
      host: '127.0.0.1',
      port: 0,
      sni: () => returned,
      ...versions,
    });

    const client = connect('127.0.0.1', endpoint.address.port, {
      rejectUnauthorized: false, servername: 'anything',
      ...versions,
    });
    await assert.rejects(client.opened, { name: 'Error' });
    await assert.rejects(client.closed, { name: 'Error' });
    assert.strictEqual(
      (await within(failed.promise, 'the session error')).code, code);

    await endpoint.close();
  }
}

// The SNI callback's return value is checked for being a context, not merely
// for being an object. Unwrapping validates the internal field count with a
// DCHECK only, so in a release build any other native wrapper would have been
// reinterpreted as a context and its SSL_CTX read out of whatever was there.
for (const versions of [V12, V13]) {
  const { Gzip } = await import('node:zlib');
  const nativeButNotAContext = new Gzip();

  // No identity is selected, so the handshake goes on without a usable one
  // and fails on the server.
  const { onsession, failed } = expectSessions(1, [1], versions === V12 ?
    /no shared cipher/ : /no suitable signature algorithm/);
  const server = listen(onsession, {
    cert: agent1Cert,
    key: agent1Key,
    host: '127.0.0.1',
    port: 0,
    // A different kind of native object, not a DTLSSecureContext.
    sni: () => nativeButNotAContext,
    ...versions,
  });

  const client = connect('127.0.0.1', server.address.port, {
    servername: 'a.example',
    rejectUnauthorized: false,
    ...versions,
  });
  await assert.rejects(client.opened, { name: 'Error' });
  await assert.rejects(client.closed, { name: 'Error' });

  await failed();
  await server.close();
}

// The sni option belongs to the context. It can be given to
// createSecureContext(), and combining it with a prepared secureContext is
// refused rather than silently reconfiguring a shared context.
for (const versions of [V12, V13]) {
  const identity = { cert: agent1Cert, key: agent1Key };

  const prepared = createSecureContext({
    cert: agent1Cert,
    key: agent1Key,
    isServer: true,
    sni: { 'named.example': identity },
    ...versions,
  });

  // The named session and, under DTLS 1.2, the refused one's.
  const { onsession, failed } = versions === V12 ?
    expectSessions(2, [2], /callback failed/) : expectSessions(1);
  const server = listen(onsession, {
    secureContext: prepared, host: '127.0.0.1', port: 0,
  });

  const named = connect('127.0.0.1', server.address.port, {
    servername: 'named.example', rejectUnauthorized: false,
    ...versions,
  });
  await named.opened;
  await named.close();

  // No '*' entry, so anything else is refused, exactly as when the map is
  // given to listen() directly.
  const other = connect('127.0.0.1', server.address.port, {
    servername: 'other.example', rejectUnauthorized: false,
    ...versions,
  });
  await assert.rejects(other.opened, { name: 'Error' });
  await assert.rejects(other.closed, { name: 'Error' });

  await failed();
  await server.close();

  // Both at once is refused: the context already carries its identities.
  assert.throws(() => listen(() => {}, {
    secureContext: prepared,
    host: '127.0.0.1',
    port: 0,
    sni: { 'late.example': identity },
  }), { code: 'ERR_INVALID_ARG_VALUE' });

  // And it means nothing on a client.
  assert.throws(() => createSecureContext({
    sni: { 'a.example': identity },
  }), { code: 'ERR_INVALID_ARG_VALUE' });
}

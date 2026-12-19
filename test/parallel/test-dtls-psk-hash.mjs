// Flags: --experimental-dtls --no-warnings

// Test: the hash a DTLS 1.3 pre-shared key is bound to.
//
// A TLS 1.3 PSK can only be used with cipher suites of one hash (RFC 8446
// section 4.2.11). A key may name it as { key, hash }; without one it is
// SHA-256. The server chooses a suite the key can be used with even when it
// also holds a certificate, and a client offers suites of its key's hash.
// DTLS 1.2 binds keys to no hash and ignores it.

import { hasCrypto, mustCall, mustNotCall, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { connect, listen } = await import('node:dtls');

const KEY = Buffer.from('0123456789abcdef0123456789abcdef');
const HOST = '127.0.0.1';
const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };
const CERT = {
  cert: fixtures.readKey('agent1-cert.pem').toString(),
  key: fixtures.readKey('agent1-key.pem').toString(),
};

// The suite a hash is expected to produce: the server's preferred suite of
// that hash among those the client offered.
const SUITE = {
  sha256: /^TLS_(AES_128_GCM|CHACHA20_POLY1305)_SHA256$/,
  sha384: /^TLS_AES_256_GCM_SHA384$/,
};

function open(endpoint, options) {
  return connect(HOST, endpoint.address.port, options);
}

// A handshake that fails rejects opened, and then closed with the same error.
async function expectFailure(session, expected) {
  await assert.rejects(session.opened, expected);
  const error = await session.opened.then(assert.fail, (err) => err);
  await assert.rejects(session.closed, (err) => err === error);
}

async function expectPSK(endpoint, options, hash) {
  const client = open(endpoint, { ...options, ...V13 });
  await client.opened;
  assert.match(client.cipher.standardName, SUITE[hash]);
  // Authenticated by the key, not by the server's certificate.
  assert.strictEqual(client.peerCertificate, undefined);
  assert.strictEqual(client.authorized, true);
  await client.close();
}

// A map entry and a client key naming their hash, with and without a
// certificate on the server. The server with a certificate is the case that
// used to fail: it took the client's first suite whatever the key's hash.
for (const hash of ['sha256', 'sha384']) {
  for (const cert of [{}, CERT]) {
    const endpoint = listen(mustCall(), {
      psk: { 'device-42': { key: KEY, hash } },
      host: HOST, port: 0, ...cert, ...V13,
    });
    await expectPSK(endpoint, {
      psk: { identity: 'device-42', key: KEY, hash },
    }, hash);
    await endpoint.close();
  }
}

// Without a hash a key is SHA-256, as it always was, and a plain key in the
// map is the same as { key } with no hash.
for (const entry of [KEY, { key: KEY }, { key: KEY, hash: 'sha256' }]) {
  const endpoint = listen(mustCall(), {
    psk: { 'device-42': entry }, host: HOST, port: 0, ...CERT, ...V13,
  });
  await expectPSK(endpoint, {
    psk: { identity: 'device-42', key: KEY },
  }, 'sha256');
  await endpoint.close();
}

// The callback forms. A server's may return the key alone or { key, hash };
// a client's adds hash to { identity, key }. The client's is asked once per
// ClientHello, the server's once per handshake: without a certificate for
// the first ClientHello, its answer then kept for the second, and with one
// for the second alone, once the client has returned the cookie. A client
// callback's hash is not known when its suites are written, so it offers
// both hashes. The server picks the key's -- with a certificate, as the
// length of the client's binder gives it, the key not being known yet.
for (const hash of ['sha256', 'sha384']) {
  for (const cert of [{}, CERT]) {
    const endpoint = listen(mustCall(), {
      psk: mustCall((identity) => {
        assert.strictEqual(identity, 'device-42');
        return hash === 'sha256' ? KEY : { key: KEY, hash };
      }),
      host: HOST, port: 0, ...cert, ...V13,
    });
    await expectPSK(endpoint, {
      psk: mustCall((hint) => {
        assert.strictEqual(hint, undefined);
        return { identity: 'device-42', key: KEY, hash };
      }, 2),
    }, hash);
    await endpoint.close();
  }
}

// A client that orders its suites against its key -- as one from another
// implementation may -- is still served with the key: the server looks the
// key up before it chooses, and narrows its choice to the key's hash.
for (const [hash, ciphers] of [
  ['sha256', 'TLS_AES_256_GCM_SHA384:TLS_AES_128_GCM_SHA256'],
  ['sha384', 'TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384'],
]) {
  const endpoint = listen(mustCall(), {
    psk: { 'device-42': { key: KEY, hash } },
    host: HOST, port: 0, ...CERT, ...V13,
  });
  await expectPSK(endpoint, {
    psk: { identity: 'device-42', key: KEY, hash }, ciphers,
  }, hash);
  await endpoint.close();
}

// A key the two sides bind to different hashes cannot be used. A client
// with an option offers only its own hash's suites, so the server has no
// suite for its key and ignores it, and with no certificate to fall back on
// refuses the client. A client with a callback offers both; the server
// chooses its key's hash and then finds the client's binder the wrong length
// for it, which it reports as a decode_error.
for (const [serverHash, clientHash] of [
  ['sha384', 'sha256'],
  ['sha256', 'sha384'],
]) {
  for (const callback of [false, true]) {
    const endpoint = listen(mustNotCall(), {
      psk: { 'device-42': { key: KEY, hash: serverHash } },
      host: HOST, port: 0, ...V13,
    });
    const value = { identity: 'device-42', key: KEY, hash: clientHash };
    const client = open(endpoint, {
      psk: callback ? () => value : value, ...V13,
    });
    await expectFailure(client, {
      message: callback ? /decode error/ : /decrypt error/,
    });
    await endpoint.close();
  }
}

// A server that does not know the key chooses a suite by the client's order,
// SHA-256 first for a client with a callback, and commits to it in the
// HelloRetryRequest. A SHA-384 key is then not offered again: OpenSSL would
// fail the handshake if it were. The server goes on with its certificate.
{
  const endpoint = listen(mustCall(), { host: HOST, port: 0, ...CERT, ...V13 });
  const client = open(endpoint, {
    psk: mustCall(() => ({ identity: 'device-42', key: KEY, hash: 'sha384' }),
                  2),
    rejectUnauthorized: false,
    ...V13,
  });
  await client.opened;
  assert.match(client.cipher.standardName, SUITE.sha256);
  assert.ok(client.peerCertificate);
  await client.close();
  await endpoint.close();
}

// DTLS 1.2 binds a key to no hash, so a hash is accepted and ignored there,
// including one the two sides disagree on.
for (const serverHash of ['sha256', 'sha384']) {
  const endpoint = listen(mustCall(2), {
    psk: { 'device-42': { key: KEY, hash: serverHash } },
    host: HOST, port: 0, ...V12,
  });
  for (const psk of [
    { identity: 'device-42', key: KEY, hash: 'sha384' },
    () => ({ identity: 'device-42', key: KEY, hash: 'sha256' }),
  ]) {
    const client = open(endpoint, { psk, ...V12 });
    await client.opened;
    assert.match(client.cipher.standardName, /_PSK_/);
    await client.close();
  }
  await endpoint.close();
}

// A server allowing both versions serves each with the same map.
{
  const endpoint = listen(mustCall(2), {
    psk: { 'device-42': { key: KEY, hash: 'sha384' } },
    host: HOST, port: 0,
  });
  for (const versions of [V12, V13]) {
    const client = open(endpoint, {
      psk: { identity: 'device-42', key: KEY, hash: 'sha384' }, ...versions,
    });
    const { protocol } = await client.opened;
    assert.strictEqual(protocol, versions.maxVersion);
    await client.close();
  }
  await endpoint.close();
}

// Validation of the option forms.
{
  for (const hash of ['md5', 'SHA256', 'sha512', 42, null]) {
    assert.throws(() => connect(HOST, 1234, {
      psk: { identity: 'a', key: KEY, hash },
    }), { code: 'ERR_INVALID_ARG_VALUE', message: /options\.psk\.hash/ });
    assert.throws(() => listen(() => {}, {
      psk: { a: { key: KEY, hash } }, host: HOST, port: 0,
    }), { code: 'ERR_INVALID_ARG_VALUE', message: /\['a'\]\.hash/ });
  }
  for (const key of [undefined, 'string', 42]) {
    assert.throws(() => listen(() => {}, {
      psk: { a: { key } }, host: HOST, port: 0,
    }), { code: 'ERR_INVALID_ARG_TYPE', message: /\['a'\]\.key/ });
  }
  assert.throws(() => listen(() => {}, {
    psk: { a: { key: Buffer.alloc(0) } }, host: HOST, port: 0,
  }), { code: 'ERR_INVALID_ARG_VALUE' });
}

// A callback returning a hash that is not one says so. The server's is first
// asked before the client's address is validated, so it is reported on the
// endpoint; the client's is reported through opened.
{
  process.on('uncaughtException', mustNotCall());

  const endpoint = listen(mustNotCall(), {
    psk: () => ({ key: KEY, hash: 'md5' }), host: HOST, port: 0, ...V13,
  });
  const reported = Promise.withResolvers();
  endpoint.onerror = mustCall((err) => reported.resolve(err));
  const client = open(endpoint, {
    psk: { identity: 'device-42', key: KEY }, ...V13,
  });
  await expectFailure(client, { name: 'Error' });
  const error = await reported.promise;
  assert.strictEqual(error.name, 'TypeError');
  assert.match(error.message, /'hash' must be 'sha256' or 'sha384'/);
  await endpoint.close();

  const server = listen(() => {}, {
    psk: { 'device-42': KEY }, host: HOST, port: 0, ...V13,
  });
  for (const [psk, expected] of [
    [() => ({ identity: 'device-42', key: KEY, hash: 'md5' }),
     /'hash' must be 'sha256' or 'sha384'/],
    [() => ({ identity: 'device-42', key: KEY,
              get hash() { throw new Error('hash getter threw'); } }),
     /hash getter threw/],
  ]) {
    const session = open(server, { psk, ...V13 });
    await expectFailure(session, { message: expected });
  }
  await server.close();

  process.removeAllListeners('uncaughtException');
}

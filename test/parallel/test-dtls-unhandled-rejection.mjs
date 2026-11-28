// Flags: --experimental-dtls --no-warnings

// Test: a failed session's opened and closed promises are handled when the
// session has an onerror handler. Without one, a failure is an unhandled
// rejection on the promise for the phase it happened in, opened during the
// handshake and closed after it, unless that promise is observed. The same
// holds for an endpoint's closed promise and endpoint.onerror. A session
// closed or destroyed by the application before its handshake completes,
// without an error, reports nothing.
//
// A remote peer can make a server session fail, so a rejection that went
// unreported would hide a failure from an application that had not asked to
// be told of it some other way. Setting onerror is that way.

import { hasCrypto, skip, mustCall, mustNotCall } from '../common/index.mjs';
import assert from 'node:assert';
import dgram from 'node:dgram';
import { once } from 'node:events';
import * as fixtures from '../common/fixtures.mjs';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { createCipheriv, createHmac } = await import('node:crypto');
const { listen, connect } = await import('node:dtls');

const HOST = '127.0.0.1';
const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();
const ca = fixtures.readKey('ca1-cert.pem').toString();

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// Each unhandled rejection must be one the current case expects: a promise,
// and a pattern for the message of the error it rejected with.
//
// Per version: a client session's opened (1), a server session's opened (1).
// Then a server session's closed after the handshake (1, DTLS 1.3 only) and
// an endpoint's closed (1).
const expected = new Map();
let allReported;
process.on('unhandledRejection', mustCall((reason, promise) => {
  const pattern = expected.get(promise);
  assert.ok(pattern, `unexpected unhandled rejection: ${reason?.message}`);
  assert.match(reason.message, pattern);
  expected.delete(promise);
  if (expected.size === 0) allReported.resolve();
}, 2 * 2 + 1 + 1));

// Expects exactly these promises to be reported as unhandled rejections, and
// returns a promise for when they all have been.
function expectUnhandled(entries) {
  assert.strictEqual(expected.size, 0);
  allReported = Promise.withResolvers();
  for (const [promise, pattern] of entries) expected.set(promise, pattern);
  return allReported.promise;
}

// Unhandled rejections are reported once the task queues have drained after
// the callback in which the promises rejected. The next turn of the event
// loop comes after that.
const nextTurn = () => new Promise(setImmediate);

// A client that fails verification of the server's certificate, and the
// server session that then fails on the client's bad_certificate alert.
function serverNameMismatch(versions, onsession) {
  const server = listen(onsession, {
    cert, key, host: HOST, port: 0, ...versions,
  });
  const client = connect(HOST, server.address.port, {
    ca: [ca], servername: 'wrong.example.com', ...versions,
  });
  return { server, client };
}

// A server that requires a client certificate, which the client does not
// send: the server session fails first, and the client on its alert.
function missingClientCert(versions, onsession) {
  const server = listen(onsession, {
    cert, key, ca: [ca], requestCert: true, host: HOST, port: 0, ...versions,
  });
  const client = connect(HOST, server.address.port, {
    rejectUnauthorized: false, ...versions,
  });
  return { server, client };
}

for (const versions of [V12, V13]) {
  // (a) With onerror set on both sides, neither session's promises are ever
  // touched, and nothing is reported.
  {
    const serverFailed = Promise.withResolvers();
    const onsession = mustCall((session) => {
      session.onerror = mustCall((err) => {
        assert.match(err.message, /alert bad certificate/);
        serverFailed.resolve();
      });
    });
    const { server, client } = serverNameMismatch(versions, onsession);
    const clientFailed = Promise.withResolvers();
    client.onerror = mustCall((err) => {
      assert.match(err.message, /certificate verify failed/);
      clientFailed.resolve();
    });

    await Promise.all([clientFailed.promise, serverFailed.promise]);
    await nextTurn();
    await server.close();
  }

  // The same with the server failing first.
  {
    const serverFailed = Promise.withResolvers();
    const onsession = mustCall((session) => {
      session.onerror = mustCall((err) => {
        assert.match(err.message, /peer did not return a certificate/);
        serverFailed.resolve();
      });
    });
    const { server, client } = missingClientCert(versions, onsession);
    const clientFailed = Promise.withResolvers();
    client.onerror = mustCall(() => clientFailed.resolve());

    await Promise.all([clientFailed.promise, serverFailed.promise]);
    await nextTurn();
    await server.close();
  }

  // (b) A client session without onerror whose promises nobody observes:
  // opened is reported, with the handshake's error. closed rejects with the
  // same error but is not reported: the failure is reported once, on opened.
  {
    const serverFailed = Promise.withResolvers();
    const { server, client } = serverNameMismatch(versions, mustCall((s) => {
      s.onerror = mustCall(() => serverFailed.resolve());
    }));
    const reported = expectUnhandled([
      [client.opened, /certificate verify failed/],
    ]);

    await Promise.all([reported, serverFailed.promise]);
    await server.close();
  }

  // A server session without onerror, the same.
  {
    let reported;
    const { server, client } = missingClientCert(versions, mustCall((s) => {
      reported = expectUnhandled([
        [s.opened, /peer did not return a certificate/],
      ]);
    }));
    const clientFailed = Promise.withResolvers();
    client.onerror = mustCall(() => clientFailed.resolve());

    await clientFailed.promise;
    await reported;
    await server.close();
  }

  // Without onerror, awaiting opened alone handles a failed handshake.
  // closed rejects with the same error, and is not reported either.
  {
    const serverFailed = Promise.withResolvers();
    const { server, client } = serverNameMismatch(versions, mustCall((s) => {
      s.onerror = mustCall(() => serverFailed.resolve());
    }));
    let openError;
    try {
      await client.opened;
      assert.fail('opened resolved');
    } catch (err) {
      openError = err;
    }
    assert.match(openError.message, /certificate verify failed/);

    await serverFailed.promise;
    await nextTurn();
    await assert.rejects(client.closed, (err) => err === openError);
    await server.close();
  }

  // A server session, the same.
  {
    const serverFailed = Promise.withResolvers();
    const { server, client } = missingClientCert(versions, mustCall((s) => {
      s.opened.catch(mustCall((err) => {
        assert.match(err.message, /peer did not return a certificate/);
        serverFailed.resolve();
      }));
    }));
    const clientFailed = Promise.withResolvers();
    client.onerror = mustCall(() => clientFailed.resolve());

    await Promise.all([clientFailed.promise, serverFailed.promise]);
    await nextTurn();
    await server.close();
  }
}

// (e) A client session the application closes, or destroys without an
// error, before its handshake completes rejects opened with ERR_INVALID_STATE,
// and that is not reported. So does a server session whose endpoint the
// application closes. The peer is a UDP socket that never answers.
for (const teardown of ['close', 'destroy']) {
  const peer = dgram.createSocket('udp4');
  peer.bind(0, HOST);
  await once(peer, 'listening');
  const client = connect(HOST, peer.address().port, { ca: [ca] });
  client[teardown]();

  await nextTurn();
  await assert.rejects(client.opened, { code: 'ERR_INVALID_STATE' });
  await client.closed;
  peer.close();
}

// The same for a server session whose handshake is in progress when the
// application closes its endpoint. The listen() callback runs during the
// handshake; the client is destroyed there, so it never answers.
for (const versions of [V12, V13]) {
  const arrived = Promise.withResolvers();
  const server = listen(mustCall((session) => {
    client.destroy();
    arrived.resolve(session);
  }), { cert, key, host: HOST, port: 0, ...versions });
  const client = connect(HOST, server.address.port, {
    rejectUnauthorized: false, ...versions,
  });
  const session = await arrived.promise;
  assert.strictEqual(session.destroyed, false);

  await server.close();
  await nextTurn();
  await assert.rejects(session.opened, { code: 'ERR_INVALID_STATE' });
  await session.closed;
}

// (c) A failure after the handshake rejects closed with the error onerror is
// given, and without onerror that rejection is reported; opened has already
// resolved. The failure is the one in test-dtls-known-issues.mjs: a relay
// sends the server a DTLS 1.3 record carrying 2^14 bytes of data, protected
// with the client's keys, and OpenSSL ends the association with
// record_overflow. Building such a record needs DTLS 1.3 record protection,
// so this runs under DTLS 1.3 only.

const SUITE = 'TLS_AES_128_GCM_SHA256';
const CT_APPLICATION_DATA = 23;

// HKDF-Expand-Label with the "dtls13" prefix (RFC 9147 section 5.9), for
// SHA-256 and outputs of at most one hash length.
function expandLabel(secret, label, length) {
  const full = Buffer.from(`dtls13${label}`);
  const info = Buffer.concat([
    Buffer.from([length >> 8, length & 0xff, full.length]),
    full,
    Buffer.from([0, 1]),  // Empty context, then HKDF's block counter.
  ]);
  return createHmac('sha256', secret).update(info).digest()
    .subarray(0, length);
}

// Protects one record as the owner of `secret` would (RFC 9147 section 4).
function protect(secret, epoch, sequence, type, content) {
  const writeKey = expandLabel(secret, 'key', 16);
  const iv = expandLabel(secret, 'iv', 12);
  const snKey = expandLabel(secret, 'sn', 16);

  const inner = Buffer.concat([content, Buffer.from([type])]);
  const length = inner.length + 16;
  const header = Buffer.from([
    0x2c | (epoch & 3), sequence >> 8, sequence & 0xff,
    length >> 8, length & 0xff,
  ]);
  const nonce = Buffer.from(iv);
  nonce.writeUInt32BE((nonce.readUInt32BE(8) ^ sequence) >>> 0, 8);
  const cipher = createCipheriv('aes-128-gcm', writeKey, nonce);
  cipher.setAAD(header);
  const ciphertext = Buffer.concat([
    cipher.update(inner), cipher.final(), cipher.getAuthTag(),
  ]);
  // Record number encryption (RFC 9147 section 4.2.3).
  const mask = createCipheriv('aes-128-ecb', snKey, null)
    .update(ciphertext.subarray(0, 16));
  header[1] ^= mask[0];
  header[2] ^= mask[1];
  return Buffer.concat([header, ciphertext]);
}

// A UDP relay between a client and `server`, which can also send datagrams
// of its own to the server from the address the client's come from.
async function relay(server) {
  const front = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  let client;
  const toServer = (msg) => back.send(msg, server.address.port, HOST);
  front.on('message', (msg, rinfo) => {
    client = rinfo;
    toServer(msg);
  });
  back.on('message', (msg) => front.send(msg, client.port, client.address));
  front.bind(0, HOST);
  back.bind(0, HOST);
  await Promise.all([once(front, 'listening'), once(back, 'listening')]);
  return {
    port: front.address().port,
    toServer,
    close() {
      front.close();
      back.close();
    },
  };
}

// Opens a session through a relay, then makes the server's side of it fail.
// Returns the server session and the client, which fails on the server's
// record_overflow alert.
async function failAfterHandshake(onsession) {
  const serverSession = Promise.withResolvers();
  const server = listen(mustCall((session) => {
    onsession(session);
    serverSession.resolve(session);
  }), { cert, key, host: HOST, port: 0, ...V13 });
  const proxy = await relay(server);

  const client = connect(HOST, proxy.port, {
    rejectUnauthorized: false, ciphers: SUITE, ...V13,
  });
  let secret;
  client.onkeylog = (line) => {
    const [label, , value] = `${line}`.trim().split(' ');
    if (label === 'CLIENT_TRAFFIC_SECRET_0') secret = Buffer.from(value, 'hex');
  };
  const alerted = Promise.withResolvers();
  client.onerror = mustCall(alerted.resolve);
  await client.opened;
  const session = await serverSession.promise;
  await session.opened;

  // A sequence number well past any the client has used in epoch 3.
  proxy.toServer(protect(secret, 3, 1000, CT_APPLICATION_DATA,
                         Buffer.alloc(16384, 0x61)));
  const alert = await alerted.promise;
  assert.match(alert.message, /alert record overflow/);
  return { server, proxy, session, client, alert };
}

// With onerror: closed rejects with the very error onerror was given, and
// nothing is reported.
{
  let reportedError;
  const { server, proxy, session, client, alert } =
    await failAfterHandshake(mustCall((s) => {
      s.onerror = mustCall((err) => { reportedError = err; });
    }));
  await nextTurn();

  assert.match(reportedError.message, /record layer failure/);
  await assert.rejects(session.closed, (err) => err === reportedError);
  await assert.rejects(client.closed, (err) => err === alert);

  proxy.close();
  await server.close();
}

// Without onerror: the server session's closed is reported, with the same
// error. Its opened resolved with the handshake, so it is not.
{
  let reported;
  const { server, proxy } = await failAfterHandshake(mustCall((s) => {
    reported = expectUnhandled([[s.closed, /record layer failure/]]);
  }));
  await reported;

  proxy.close();
  await server.close();
}

// (d) endpoint.destroy(error) rejects endpoint.closed with that error. With
// endpoint.onerror set nothing is reported; without it, the rejection is.
// destroy() reports the error through closed alone, so onerror is not called.
{
  const endpoint = listen(mustNotCall(), { cert, key, host: HOST, port: 0 });
  endpoint.onerror = mustNotCall();
  const error = new Error('endpoint destroyed');
  endpoint.destroy(error);

  await nextTurn();
  await assert.rejects(endpoint.closed, (err) => err === error);
}

{
  const endpoint = listen(mustNotCall(), { cert, key, host: HOST, port: 0 });
  const reported = expectUnhandled([[endpoint.closed, /^endpoint destroyed$/]]);
  endpoint.destroy(new Error('endpoint destroyed'));
  await reported;
}

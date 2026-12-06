// Flags: --experimental-dtls --no-warnings

// Test: DTLS 1.3 behaviour that OpenSSL 4.1 defects affect or affected (see
// "Known issues" in doc/api/dtls.md), and that Node.js stays clear of them.
//
// Each can only be reached by a peer that is not OpenSSL, so a relay between
// a Node.js client and server plays that peer: it takes the client's traffic
// secrets from its key log and protects records of its own with them (RFC
// 9147 section 4), which the server cannot tell from the client's.
//
// * A DTLS 1.3 server that has sent its first flight takes an ACK the client
//   sends before its own flight in its stride. OpenSSL 4.1.0 ended the
//   handshake with unexpected_message (openssl/openssl#33242); DTLS 1.3
//   requires 4.1.1, which fixed it. A Node.js client never sends one, so
//   losing parts of the server's first flight only costs a retransmission.
// * A DTLS 1.3 receiver ends the association with record_overflow on a
//   record carrying 2^14 bytes of data, because it counts the inner content
//   type byte against the limit. send() stops a byte short of that.

import { hasCrypto, skip, mustCall } from '../common/index.mjs';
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

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// A small MTU spreads the server's first flight over several datagrams, so
// the relay can lose some of them and let others through.
const MTU = 400;

// Pinned so that the relay knows the record protection to apply.
const SUITE = 'TLS_AES_128_GCM_SHA256';

const CT_APPLICATION_DATA = 23;
const CT_ACK = 26;

// A DTLS 1.3 record with a unified header (RFC 9147 section 4) carries
// the bits 001 at the top of its first byte; anything else the server sends
// during the handshake is a plaintext DTLSPlaintext record (content type 22).
function isProtected(datagram) {
  return (datagram[0] & 0xe0) === 0x20;
}

// HKDF-Expand-Label with the "dtls13" prefix (RFC 9147 section 5.9),
// for SHA-256 and outputs of at most one hash length.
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

// Protects one record as the owner of `secret` would, in the epoch it
// belongs to, with the 16-bit sequence number and the length field present.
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

// An ACK record body (RFC 9147 section 7): the record numbers it covers.
function ackBody(records) {
  const body = Buffer.alloc(2 + 16 * records.length);
  body.writeUInt16BE(16 * records.length, 0);
  records.forEach(([epoch, sequence], i) => {
    body.writeBigUInt64BE(BigInt(epoch), 2 + 16 * i);
    body.writeBigUInt64BE(BigInt(sequence), 10 + 16 * i);
  });
  return body;
}

// A UDP relay standing between a client and `server`. Each datagram is
// handed to `onServer` or `onClient` with a function that forwards it, and
// is dropped unless that is called. `toServer` sends a datagram of the
// relay's own to the server, from the address the client's come from.
async function relay(server, { onServer, onClient }) {
  const front = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  let client;
  const toServer = (msg) => back.send(msg, server.address.port, HOST);
  front.on('message', (msg, rinfo) => {
    client = rinfo;
    onClient(msg, () => toServer(msg));
  });
  back.on('message', (msg) => {
    onServer(msg, () => front.send(msg, client.port, client.address));
  });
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

// Resolves with each secret the session's key log reports, by label.
function secrets(session) {
  const found = {};
  const waiting = {};
  session.onkeylog = (line) => {
    const [label, , secret] = `${line}`.trim().split(' ');
    found[label] = Buffer.from(secret, 'hex');
    waiting[label]?.(found[label]);
  };
  return {
    get: (label) => found[label],
    // Called synchronously from the key log callback once the secret is
    // known, so the relay acts before the session's next datagram rather
    // than whenever a promise continuation would next run.
    when: (label, fn) => {
      if (found[label]) fn(found[label]);
      else waiting[label] = fn;
    },
  };
}

// Case 1: a Node.js client never acknowledges any part of the server's
// first flight, so losing datagrams of it is recovered by retransmission.
// Every drop pattern here leaves the client holding part of the flight,
// which is when an implementation following RFC 9147 section 7.1 sends a
// partial ACK -- and Case 2 shows that the server would abort on it. Under
// DTLS 1.2 there are no ACKs at all.
//
// The first transmission of a flight is written in one burst by one
// SSL_do_handshake() call, long before any retransmission timer, so a
// datagram's position in it is fixed and the drops are deterministic.
const dropCases = [
  // DTLS 1.2: datagrams after the HelloVerifyRequest, counting from 1.
  [V12, 'second datagram', (n) => n === 2],
  [V12, 'second and third datagrams', (n) => n === 2 || n === 3],
  // DTLS 1.3: protected datagrams (EncryptedExtensions onward), from 1.
  [V13, 'first protected datagram', (n, p) => p === 1],
  [V13, 'second and third protected datagrams',
   (n, p) => p === 2 || p === 3],
  // DTLS 1.3: the first datagram of the ServerHello, so the client holds
  // records it cannot decrypt yet. A client of another implementation may
  // answer that with an empty ACK in an unprotected record (RFC 9147
  // section 7.1), which the relay sends on its behalf: the server discards
  // it rather than aborting.
  [V13, 'first ServerHello datagram', (n, p) => n === 1, true],
];

// An empty ACK in a DTLSPlaintext record: content type, version, epoch 0, a
// 48-bit sequence number, the length, and an empty list of record numbers.
const plaintextEmptyAck = Buffer.from([
  CT_ACK, 0xfe, 0xfd, 0, 0, 0, 0, 0, 0, 0, 100, 0, 2, 0, 0,
]);

for (const [versions, what, shouldDrop, emptyAck] of dropCases) {
  const server = listen(mustCall((session) => {
    session.onmessage = mustCall((data) => session.send(data));
  }), { cert, key, host: HOST, port: 0, mtu: MTU, ...versions });

  let count = 0;           // Server datagrams after the cookie exchange.
  let protectedCount = 0;  // Those of them that are protected.
  let retransmitting = false;
  let dropped = 0;
  let droppedLate = false;
  const proxy = await relay(server, {
    onClient: (msg, forward) => forward(),
    onServer: (msg, forward) => {
      // The first server datagram is the HelloVerifyRequest or the
      // HelloRetryRequest; the first flight starts after it.
      if (count++ === 0) return forward();
      // Under DTLS 1.3 a retransmission starts again at the ServerHello,
      // after the protected tail of the first transmission. The drops must
      // all fall in the first transmission for the case to mean anything.
      if (isProtected(msg)) protectedCount++;
      else if (protectedCount > 0) retransmitting = true;
      if (shouldDrop(count - 1, isProtected(msg) ? protectedCount : 0)) {
        droppedLate ||= retransmitting;
        dropped++;
        if (emptyAck) proxy.toServer(plaintextEmptyAck);
        return;
      }
      forward();
    },
  });

  const client = connect(HOST, proxy.port, {
    rejectUnauthorized: false, mtu: MTU, ...versions,
  });
  const echoed = Promise.withResolvers();
  client.onmessage = (data) => echoed.resolve(`${data}`);
  await client.opened;
  assert.ok(dropped > 0, `nothing was dropped for the ${what}`);
  assert.ok(!droppedLate, `the ${what} is not in the first flight`);
  client.send('ping');
  assert.strictEqual(await echoed.promise, 'ping');

  await client.close();
  proxy.close();
  await server.close();
}

// Case 2: the scenario of openssl/openssl#33242. Played by the relay on the
// client's behalf, an ACK reaching a DTLS 1.3 server between its first
// flight and the client's response, whatever it covers, no longer ends the
// handshake: OpenSSL 4.1.1, which DTLS 1.3 requires, takes it.
//
// The server's record numbers are not visible to the relay, so the ACKs name
// plausible ones.
const ackCases = [
  // A partial ACK after the client lost the rest of the flight (RFC 9147
  // section 7.1).
  ['partial', [[2, 0], [2, 1]], 'drop'],
  // An empty ACK, which a client sends when it holds records it cannot use
  // yet (RFC 9147 section 7.1).
  ['empty', [], 'drop'],
  // A full ACK sent ahead of a response the client is slow to produce,
  // which RFC 9147 section 7.1 permits: the client's Finished is held back
  // until the ACK has been sent in front of it.
  ['complete', [[2, 0], [2, 1], [2, 2], [2, 3]], 'hold'],
];

for (const [what, records, mode] of ackCases) {
  const serverSession = Promise.withResolvers();
  const server = listen(mustCall(serverSession.resolve),
                        { cert, key, host: HOST, port: 0, mtu: MTU, ...V13 });

  let keys;
  let held;
  const dropped = [];
  let protectedCount = 0;
  let sent = false;
  // An ACK protected with the client's handshake keys, from a sequence
  // number the client does not reach. It has to be within the server's
  // 64-record replay window of the client's own records, or the server would
  // discard those as replays once it had read the ACK. Once it has gone, the rest of the
  // server's flight is let through to the client, as a network that only
  // delayed it would: the server answers the ACK with an alert at once, and
  // a client still missing records of the flight would not act on it. The
  // ACK still reaches the server ahead of anything the client sends next,
  // which leaves through the same socket after it.
  const sendAck = (proxy, secret) => {
    if (sent) return;
    sent = true;
    proxy.toServer(protect(secret, 2, 32, CT_ACK, ackBody(records)));
    held?.();
    for (const forward of dropped.splice(0)) forward();
  };
  const proxy = await relay(server, {
    onServer: (msg, forward) => {
      if (mode === 'drop' && !sent && isProtected(msg) &&
          ++protectedCount > 1) {
        // Only the first protected datagram gets through until the ACK has
        // been sent, so the client holds part of the flight and is still
        // waiting for the rest. The server reads the ACK before anything
        // the client sends once the rest arrives.
        dropped.push(forward);
        keys.when('CLIENT_HANDSHAKE_TRAFFIC_SECRET',
                  (secret) => sendAck(proxy, secret));
        return;
      }
      forward();
    },
    onClient: (msg, forward) => {
      if (mode === 'hold' && isProtected(msg) && !sent) {
        held = forward;
        sendAck(proxy, keys.get('CLIENT_HANDSHAKE_TRAFFIC_SECRET'));
        return;
      }
      forward();
    },
  });

  const client = connect(HOST, proxy.port, {
    rejectUnauthorized: false, mtu: MTU, ciphers: SUITE, ...V13,
  });
  keys = secrets(client);

  const session = await serverSession.promise;
  const received = Promise.withResolvers();
  session.onmessage = (data) => received.resolve(`${data}`);
  await Promise.all([session.opened, client.opened]);
  assert.ok(sent, `the ${what} ACK was not sent`);
  client.send(what);
  assert.strictEqual(await received.promise, what);

  await client.close();

  proxy.close();
  await server.close();
}

// Case 3: the DTLS 1.3 record size limit. A record carrying 2^14 bytes of
// application data is valid (RFC 8446 section 5.4), but OpenSSL ends the
// association with record_overflow on receiving it, so send() refuses more
// than 2^14 - 1 under DTLS 1.3. The relay sends the record a peer of another
// implementation could send, and one a byte shorter, which arrives intact.
for (const [size, overflows] of [[16383, false], [16384, true]]) {
  const outcome = Promise.withResolvers();
  let serverSession;
  const server = listen(mustCall((session) => {
    serverSession = session;
    session.onmessage = (data) => outcome.resolve(data.length);
    // A failure after the handshake reaches onerror, and the session is then
    // destroyed: `closed` rejects with the same error.
    session.onerror = (error) => outcome.resolve(error);
  }), { cert, key, host: HOST, port: 0, ...V13 });

  const proxy = await relay(server, {
    onServer: (msg, forward) => forward(),
    onClient: (msg, forward) => forward(),
  });
  const client = connect(HOST, proxy.port, {
    rejectUnauthorized: false, ciphers: SUITE, ...V13,
  });
  const keys = secrets(client);
  const alert = Promise.withResolvers();
  client.onerror = alert.resolve;
  await client.opened;
  assert.throws(() => client.send(Buffer.alloc(16384)),
                { code: 'ERR_OUT_OF_RANGE' });

  // A sequence number well past any the client has used in epoch 3.
  proxy.toServer(protect(keys.get('CLIENT_TRAFFIC_SECRET_0'), 3, 1000,
                         CT_APPLICATION_DATA, Buffer.alloc(size, 0x61)));
  const result = await outcome.promise;
  if (overflows) {
    // OpenSSL reports the receiving side's failure only as a record layer
    // failure; the alert it sends names the cause.
    assert.match(result.message, /record layer failure/);
    await assert.rejects(serverSession.closed, (error) => error === result);
    const alerted = await alert.promise;
    assert.match(alerted.message, /alert record overflow/);
    await assert.rejects(client.closed, (error) => error === alerted);
  } else {
    assert.strictEqual(result, size);
  }

  client.destroy();
  proxy.close();
  await server.close();
}

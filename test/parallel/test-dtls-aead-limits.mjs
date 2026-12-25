// Flags: --experimental-dtls --no-warnings --expose-internals

// Test: the AEAD usage limits of RFC 9147 section 4.5.3. A DTLS 1.3 client
// updates the keys in both directions before it, or the server, protects
// too many records with one key, and before too many records fail
// authentication under its receiving keys. A DTLS 1.3 server updates them
// before too many records fail authentication under its own receiving keys,
// which only it can see, and before it protects too many records itself if
// its client has not updated them by then. A session that reaches a limit
// fails: a DTLS 1.2 session, which cannot update its keys, at either limit,
// and a DTLS 1.3 session whose update could not start in time. The limits
// are lowered with a test-only binding so that no test sends millions of
// records; sessionStats.recordsRejected counts the rejected records.

import { hasCrypto, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import dgram from 'node:dgram';
import { once } from 'node:events';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { connect, listen } = await import('node:dtls');
const { internalBinding } = (await import('internal/test/binding')).default;
const { setAeadLimitsForTesting } = internalBinding('dtls');

const HOST = '127.0.0.1';
const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();
const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// Every message is this long, so a relay can tell a datagram carrying one
// from the handshake records, ACKs and KeyUpdates around it, all of which
// are shorter.
const PAYLOAD = 200;
const message = (n) => `${n}`.padEnd(PAYLOAD, '.');

// The messages of the errors a session fails with at the limits,
// ERR_DTLS_CONFIDENTIALITY_LIMIT and ERR_DTLS_INTEGRITY_LIMIT.
const confidentialityError = (limit, cipher, reason) =>
  `DTLS session closed: the AEAD confidentiality limit for ${cipher} ` +
  `allows ${limit} records under one key; ${reason}`;
const integrityError = (count, cipher) =>
  `DTLS session closed: ${count} records failed authentication under ` +
  `one key, the AEAD integrity limit for ${cipher}`;
// The prefix of an ERR_INVALID_STATE message.
const PREFIX = 'Invalid state: ';

// Collects a session's messages and lets a test wait for the next ones.
function inbox(session) {
  const received = [];
  let waiting;
  session.onmessage = (data) => {
    received.push(data.toString());
    waiting?.();
  };
  return {
    received,
    until(count) {
      return new Promise((resolve) => {
        waiting = () => {
          if (received.length >= count) {
            waiting = undefined;
            resolve();
          }
        };
        waiting();
      });
    },
  };
}

// A client that has failed rejects closed, which close() returns, with the
// error it reported.
async function closeClient(client, failure) {
  if (failure === undefined) {
    await client.close();
  } else {
    await assert.rejects(client.close(), (err) => err === failure);
  }
}

// Connect through a relay, which passes each datagram through `toServer` or
// `toClient` and forwards what they return, and return both sessions,
// settled unless `settle` is false. Under DTLS 1.3 this waits for the
// server's tickets and their ACKs first, as test-dtls-key-update does.
async function pair(versions, { toServer = (m) => [m],
                                toClient = (m) => [m],
                                settle = true,
                                server: serverOptions = { cert, key },
                                client: clientOptions = {
                                  rejectUnauthorized: false,
                                } } = {}) {
  const relay = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  const serverSession = Promise.withResolvers();
  const endpoint = listen((session) => serverSession.resolve(session), {
    host: HOST, port: 0, ...serverOptions, ...versions,
  });
  const { port } = endpoint.address;
  let clientAddress;
  relay.on('message', (msg, rinfo) => {
    clientAddress = rinfo;
    for (const out of toServer(msg)) {
      back.send(out, port, HOST);
    }
  });
  back.on('message', (msg) => {
    for (const out of toClient(msg)) {
      relay.send(out, clientAddress.port, clientAddress.address);
    }
  });
  relay.bind(0, HOST);
  back.bind(0, HOST);
  await Promise.all([once(relay, 'listening'), once(back, 'listening')]);

  const client = connect(HOST, relay.address().port, {
    ...clientOptions, ...versions,
  });
  const tickets = Promise.withResolvers();
  let ticketCount = 0;
  client.onsessionticket = () => {
    if (++ticketCount === 2) tickets.resolve();
  };
  await client.opened;
  const server = await serverSession.promise;
  await server.opened;
  const clientInbox = inbox(client);
  const serverInbox = inbox(server);
  if (versions === V13 && settle) {
    await tickets.promise;
    client.send('settle');
    await serverInbox.until(1);
    serverInbox.received.length = 0;
  }
  const errors = { client: [], server: [] };
  client.onerror = (error) => errors.client.push(error);
  server.onerror = (error) => errors.server.push(error);
  const done = async () => {
    await closeClient(client, errors.client[0]);
    await endpoint.close();
    relay.close();
    back.close();
  };
  return { client, server, clientInbox, serverInbox, errors, done };
}

// A copy of a datagram carrying one message, with the last byte of its
// authentication tag changed. It goes to the peer ahead of the original, so
// its record number has not been seen and it reaches decryption, and fails
// there. The rest of the record -- the header, and the ciphertext a DTLS
// 1.3 record number is encrypted with -- is unchanged.
function forge(msg) {
  const copy = Buffer.from(msg);
  copy[copy.length - 1] ^= 0x01;
  return copy;
}

// Wait until neither side has a key update in progress, and check that
// every update was a complete one: the client's KeyUpdate requesting the
// server's, and the server's answer. An
// updateKey() made while an automatic update is in progress completes with
// it, and otherwise starts and completes one of the same kind.
async function settleUpdates(client, server) {
  await client.updateKey();
  const updates = server.stats.keyUpdatesSent;
  assert.deepStrictEqual(
    [client.stats.keyUpdatesSent, client.stats.keyUpdatesReceived,
     server.stats.keyUpdatesReceived],
    [updates, updates, updates]);
  return updates;
}

// Send `count` messages from `from` to `to` one at a time, each once the
// last has arrived.
async function pingSend(from, toInbox, count) {
  const start = toInbox.received.length;
  for (let i = 0; i < count; i++) {
    from.send(message(i));
    await toInbox.until(start + i + 1);
  }
}

try {
  // Without the binding the limits are those of the negotiated cipher
  // (AES-256-GCM by default), far out of reach, and nothing is rejected.
  for (const versions of [V12, V13]) {
    const { client, server, clientInbox, serverInbox, errors, done } =
      await pair(versions);
    await pingSend(client, serverInbox, 20);
    await pingSend(server, clientInbox, 20);
    assert.deepStrictEqual(errors, { client: [], server: [] });
    assert.strictEqual(client.stats.recordsRejected, 0n);
    assert.strictEqual(server.stats.recordsRejected, 0n);
    assert.strictEqual(client.stats.keyUpdatesSent, 0n);
    assert.strictEqual(client.stats.toJSON().recordsRejected, '0');
    await done();
  }

  // A DTLS 1.3 client that has protected half the confidentiality limit's
  // records with one key updates its keys, requesting the server's. Data
  // sent meanwhile is held and arrives in order. Sent all at once, more than
  // the limit itself in all.
  {
    setAeadLimitsForTesting(64, 0);
    const { client, server, serverInbox, errors, done } = await pair(V13);
    const expected = [];
    for (let i = 0; i < 200; i++) {
      client.send(message(i));
      expected.push(message(i));
    }
    await serverInbox.until(200);
    assert.deepStrictEqual(serverInbox.received, expected);
    assert.deepStrictEqual(errors, { client: [], server: [] });
    // 200 records need at least three automatic updates at 32 apiece, and
    // settleUpdates() may add one.
    const updates = await settleUpdates(client, server);
    assert(updates >= 4n, `${updates} updates`);
    await done();
  }

  // The client updates the keys when it has received half the limit's
  // records under the server's, before the server, which waits until three
  // quarters of them, does so itself.
  // The server sends a few at a time, as any server below the real limits
  // would: its client has half the limit, millions of records, to act in.
  {
    setAeadLimitsForTesting(64, 0);
    const { client, server, clientInbox, errors, done } = await pair(V13);
    const expected = [];
    for (let batch = 0; batch < 20; batch++) {
      for (let i = 0; i < 10; i++) {
        server.send(message(batch * 10 + i));
        expected.push(message(batch * 10 + i));
      }
      await clientInbox.until(expected.length);
    }
    assert.deepStrictEqual(clientInbox.received, expected);
    assert.deepStrictEqual(errors, { client: [], server: [] });
    const updates = await settleUpdates(client, server);
    assert(updates >= 4n, `${updates} updates`);
    await done();
  }

  // A server whose client has not updated the keys by the time it has
  // protected three quarters of the limit's records updates them itself,
  // here because it sends them all before the client has read any. Data sent
  // meanwhile is held and arrives in order, more than the limit itself in
  // all.
  {
    setAeadLimitsForTesting(64, 0);
    const { client, server, clientInbox, errors, done } = await pair(V13);
    const expected = [];
    await new Promise(setImmediate);
    let first;
    for (let i = 0; i < 200; i++) {
      server.send(message(i));
      expected.push(message(i));
      if (server.stats.keyUpdatesSent !== 0n) first ??= i + 1;
    }
    // The records before the burst, such as the ACK of the client's
    // message, count too.
    assert(first > 32 && first <= 48, `update after ${first} messages`);
    assert.strictEqual(server.stats.keyUpdatesSent, 1n);
    await clientInbox.until(200);
    assert.deepStrictEqual(clientInbox.received, expected);
    // Both sides still agree on the keys.
    await Promise.all([client.updateKey(), server.updateKey()]);
    await pingSend(server, clientInbox, 2);
    assert.deepStrictEqual(errors, { client: [], server: [] });
    await done();
  }

  // An updateKey() made while an automatic update is in progress completes
  // with it, rather than throwing because an update is in progress.
  {
    setAeadLimitsForTesting(64, 0);
    const { client, server, serverInbox, errors, done } = await pair(V13);
    let sent = 0;
    while (client.stats.keyUpdatesSent === 0n) client.send(message(sent++));
    assert.strictEqual(client.stats.keyUpdatesSent, 1n);
    await client.updateKey({ requestPeer: false });
    assert.deepStrictEqual([client.stats.keyUpdatesSent,
                            client.stats.keyUpdatesReceived], [1n, 1n]);
    assert.strictEqual(server.stats.keyUpdatesSent, 1n);
    client.send('after');
    await serverInbox.until(sent + 1);
    assert.strictEqual(serverInbox.received.at(-1), 'after');
    assert.deepStrictEqual(errors, { client: [], server: [] });
    await done();
  }

  // A DTLS 1.3 session reaches the confidentiality limit only if it cannot
  // start an update in time: because the peer has not acknowledged something
  // it sent earlier, here a server's session tickets, whose ACKs the relay
  // drops, or because it sends that much from a message handler. The session
  // fails one record short of the limit and spends that record on a
  // close_notify, which closes the client normally. Sent from a clean stack,
  // send() fails it as the limit is reached, so the next send() finds it
  // destroyed. Sent from a message handler, while the session is reading,
  // the failure waits for the read to finish, and until then send() refuses
  // with the same error.
  for (const nested of [false, true]) {
    setAeadLimitsForTesting(64, 0);
    // Everything the client sends after the handshake is in epoch 3, whose
    // low bits are in the first byte of the unified header.
    const toServer = (msg) =>
      (!nested && (msg[0] & 0xe3) === 0x23 ? [] : [msg]);
    const { client, server, serverInbox, errors, done } =
      await pair(V13, { toServer, settle: nested });
    let sent = 0;
    let thrown;
    const burst = () => {
      try {
        for (; sent < 100; sent++) server.send(message(sent));
      } catch (error) {
        thrown = error;
      }
    };
    const failed = Promise.withResolvers();
    server.onerror = (error) => {
      errors.server.push(error);
      failed.resolve();
    };
    if (nested) {
      server.onmessage = burst;
      client.send('go');
    } else {
      await new Promise(setImmediate);
      burst();
    }
    await failed.promise;
    const limitError = confidentialityError(
      64, 'TLS_AES_256_GCM_SHA384',
      'a key update did not complete in time');
    assert.strictEqual(thrown.code, nested ?
      'ERR_DTLS_CONFIDENTIALITY_LIMIT' : 'ERR_INVALID_STATE');
    assert.strictEqual(thrown.message,
                       nested ? limitError : `${PREFIX}Session is destroyed`);
    assert(sent > 48 && sent < 64, `${sent} sent`);
    assert.strictEqual(errors.server.length, 1);
    assert.strictEqual(errors.server[0].code,
                       'ERR_DTLS_CONFIDENTIALITY_LIMIT');
    assert.strictEqual(errors.server[0].message, limitError);
    assert.strictEqual(serverInbox.received.length, 0);
    await client.closed;
    assert.deepStrictEqual(errors.client, []);
    await done();
  }

  // A DTLS 1.2 session has no way to update its keys, so it fails at the
  // confidentiality limit: after one record fewer, keeping the last for the
  // close_notify that tells the server, which closes normally.
  {
    setAeadLimitsForTesting(20, 0);
    const { client, server, serverInbox, errors, done } = await pair(V12);
    await new Promise(setImmediate);
    const cipher = client.cipher.name;
    let sent = 0;
    assert.throws(() => {
      for (; sent < 30; sent++) client.send(message(sent));
    }, { code: 'ERR_INVALID_STATE', message: /Session is destroyed$/ });
    assert.strictEqual(sent, 19);
    assert.strictEqual(errors.client.length, 1);
    assert.strictEqual(errors.client[0].code, 'ERR_DTLS_CONFIDENTIALITY_LIMIT');
    assert.strictEqual(
      errors.client[0].message,
      confidentialityError(20, cipher, 'DTLS 1.2 cannot update its keys'));
    await serverInbox.until(19);
    await server.closed;
    assert.deepStrictEqual(errors.server, []);
    assert.strictEqual(serverInbox.received.length, 19);
    await done();
  }

  // A DTLS 1.2 session that has rejected the integrity limit's records under
  // one key fails, telling the peer with a close_notify. The relay puts a
  // forged copy ahead of each message from the client.
  for (const versions of [V12]) {
    setAeadLimitsForTesting(0, 8);
    let forging = false;
    const toServer = (msg) =>
      (forging && msg.length > PAYLOAD ? [forge(msg), msg] : [msg]);
    const { client, server, serverInbox, errors, done } =
      await pair(versions, { toServer });
    const cipher = server.cipher.name;
    forging = true;
    await pingSend(client, serverInbox, 7);
    assert.strictEqual(server.stats.recordsRejected, 7n);
    assert.deepStrictEqual(errors.server, []);
    client.send(message(7));
    await client.closed;
    assert.strictEqual(errors.server.length, 1);
    assert.strictEqual(errors.server[0].code, 'ERR_DTLS_INTEGRITY_LIMIT');
    assert.strictEqual(errors.server[0].message, integrityError(8, cipher));
    assert.strictEqual(server.stats.recordsRejected, 8n);
    // The eighth message went after its forged copy, to a session that had
    // gone.
    assert.strictEqual(serverInbox.received.length, 7);
    assert.deepStrictEqual(errors.client, []);
    await done();
  }

  // A DTLS 1.3 server whose receiving keys -- the client's sending keys --
  // have had half the integrity limit's records rejected updates the keys,
  // requesting the client's, and the count starts again under the new ones.
  // Twelve forgeries in all, more than the limit of eight, end nothing.
  {
    setAeadLimitsForTesting(0, 8);
    let forging = false;
    const toServer = (msg) =>
      (forging && msg.length > PAYLOAD ? [forge(msg), msg] : [msg]);
    const { client, server, serverInbox, errors, done } =
      await pair(V13, { toServer });
    forging = true;
    await pingSend(client, serverInbox, 12);
    assert.deepStrictEqual(errors, { client: [], server: [] });
    // Updates at the fourth, eighth and twelfth forgery.
    assert.strictEqual(server.stats.keyUpdatesSent, 3n);
    assert.strictEqual(client.stats.keyUpdatesReceived, 3n);
    assert(server.stats.recordsRejected >= 12n);
    await done();
  }

  // The limits come from the negotiated cipher. AES-CCM-8, whose 64-bit tag
  // RFC 9147 appendix B.3 allows only 2^7 forgery attempts, is the one whose
  // integrity limit a test can reach without the binding. OpenSSL only
  // negotiates it at security level 0.
  {
    setAeadLimitsForTesting(0, 0);
    const psk = Buffer.alloc(32, 7);
    const ciphers = 'PSK-AES128-CCM8:@SECLEVEL=0';
    let forging = false;
    const toServer = (msg) =>
      (forging && msg.length > PAYLOAD ? [forge(msg), msg] : [msg]);
    const { client, server, serverInbox, errors, done } = await pair(V12, {
      toServer,
      server: { psk: { device: psk }, ciphers },
      client: { psk: { identity: 'device', key: psk }, ciphers },
    });
    assert.strictEqual(server.cipher.name, 'PSK-AES128-CCM8');
    forging = true;
    await pingSend(client, serverInbox, 127);
    assert.deepStrictEqual(errors.server, []);
    client.send(message(127));
    await client.closed;
    assert.strictEqual(errors.server.length, 1);
    assert.strictEqual(errors.server[0].code, 'ERR_DTLS_INTEGRITY_LIMIT');
    assert.strictEqual(errors.server[0].message,
                       integrityError(128, 'PSK-AES128-CCM8'));
    await done();
  }

  // ccm8IntegrityLimit raises that limit, on a server (listen()) and on a
  // client (connect()). 200 forged copies of one message, more than the
  // default allows, reach each in turn and end nothing.
  for (const side of ['server', 'client']) {
    setAeadLimitsForTesting(0, 0);
    const psk = Buffer.alloc(32, 7);
    const ciphers = 'PSK-AES128-CCM8:@SECLEVEL=0';
    const ccm8IntegrityLimit = 1000;
    let forging = false;
    const forgeAll = (msg) => {
      if (!forging || msg.length <= PAYLOAD) return [msg];
      forging = false;
      return [...Array(200).fill(forge(msg)), msg];
    };
    const { client, server, clientInbox, serverInbox, errors, done } =
      await pair(V12, {
        [side === 'server' ? 'toServer' : 'toClient']: forgeAll,
        server: {
          psk: { device: psk }, ciphers,
          ...(side === 'server' && { ccm8IntegrityLimit }),
        },
        client: {
          psk: { identity: 'device', key: psk }, ciphers,
          ...(side === 'client' && { ccm8IntegrityLimit }),
        },
      });
    assert.strictEqual(server.cipher.name, 'PSK-AES128-CCM8');
    const [from, to, toInbox] = side === 'server' ?
      [client, server, serverInbox] : [server, client, clientInbox];
    forging = true;
    await pingSend(from, toInbox, 2);
    assert.strictEqual(forging, false);
    assert.deepStrictEqual(errors, { client: [], server: [] });
    assert(to.stats.recordsRejected >= 200n);
    await done();
  }

  // The option's bounds: no lower than the default, no higher than AES-CCM's
  // own limit, 2^23.5.
  for (const ccm8IntegrityLimit of [127, 11863284, 1.5, 0, -1]) {
    assert.throws(() => listen(() => {}, {
      cert, key, host: HOST, port: 0, ccm8IntegrityLimit,
    }), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => connect(HOST, 1, {
      rejectUnauthorized: false, ccm8IntegrityLimit,
    }), { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => connect(HOST, 1, {
    rejectUnauthorized: false, ccm8IntegrityLimit: '1000',
  }), { code: 'ERR_INVALID_ARG_TYPE' });

  // A DTLS 1.3 client updates the keys, requesting the server's, once half
  // the integrity limit's records have been rejected under the server's
  // keys, and the count starts again under the new ones. Twelve forgeries in
  // all, more than the limit of eight, end nothing.
  {
    setAeadLimitsForTesting(0, 8);
    let forging = false;
    const toClient = (msg) =>
      (forging && msg.length > PAYLOAD ? [forge(msg), msg] : [msg]);
    const { client, server, clientInbox, errors, done } =
      await pair(V13, { toClient });
    forging = true;
    await pingSend(server, clientInbox, 12);
    assert.deepStrictEqual(errors, { client: [], server: [] });
    // Updates at the fourth, eighth and twelfth forgery. The last is still
    // in progress when the twelfth message arrives, right behind its forged
    // copy, so settleUpdates() completes it rather than adding one.
    assert.strictEqual(await settleUpdates(client, server), 3n);
    assert.strictEqual(client.stats.recordsRejected, 12n);
    await done();
  }
} finally {
  setAeadLimitsForTesting(0, 0);
}

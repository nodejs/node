// Flags: --experimental-dtls --no-warnings

// Test: session.updateKey() rotates a DTLS 1.3 session's traffic keys with a
// KeyUpdate (RFC 9147 section 8), with or without asking the peer to update
// its own, from either side or both at once. Data keeps flowing in both
// directions across repeated updates, including data sent while an update is
// waiting for its ACK, the exporter is unaffected, each new generation of
// traffic secret is logged by both peers, a lost KeyUpdate or ACK is
// recovered from, and DTLS 1.2 refuses.

import { hasCrypto, mustCall, skip } from '../common/index.mjs';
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

const HOST = '127.0.0.1';
const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();
const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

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
    // Resolves once `count` messages in all have arrived.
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

// Connect and return both sessions, settled. Under DTLS 1.3 this waits for
// the server's session tickets and for the server to have their ACKs before
// returning, so that nothing but key updates is in flight afterwards.
async function pair(versions = V13, onsession = () => {}) {
  const serverSession = Promise.withResolvers();
  const endpoint = listen((session) => {
    onsession(session);
    serverSession.resolve(session);
  }, { host: HOST, port: 0, cert, key, ...versions });
  const client = connect(HOST, endpoint.address.port, {
    rejectUnauthorized: false, ...versions,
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
  if (versions === V13) {
    await tickets.promise;
    // The client acknowledged both tickets as they arrived, before sending
    // this, and loopback keeps the order.
    client.send('settle');
    await serverInbox.until(1);
    serverInbox.received.length = 0;
  }
  const errors = [];
  client.onerror = server.onerror = (error) => errors.push(error);
  return { endpoint, client, server, clientInbox, serverInbox, errors };
}

// Wait until `peer` has finished any KeyUpdate exchange of its own. After a
// requested update settles, the peer may still be waiting for the ACK of
// its answer, and while it is, its sends are held -- so once something it
// sends now has arrived, it is no longer waiting.
async function quiesce(peer, selfInbox) {
  peer.send('quiesce');
  for (let count = selfInbox.received.length + 1; ; count++) {
    await selfInbox.until(count);
    const index = selfInbox.received.indexOf('quiesce');
    if (index !== -1) {
      selfInbox.received.splice(index, 1);
      return;
    }
  }
}

const counts = (session) => [
  session.stats.keyUpdatesSent,
  session.stats.keyUpdatesReceived,
];

// From either side, asking for the peer's update or not. With requestPeer
// (the default) the peer answers with a KeyUpdate of its own, so both
// directions change. Without it only this side's sending keys change.
for (const from of ['client', 'server']) {
  for (const requestPeer of [undefined, true, false]) {
    const pairing = await pair();
    const { endpoint, client, server, clientInbox, serverInbox } = pairing;
    const [self, peer] = from === 'client' ? [client, server] : [server, client];

    const options = requestPeer === undefined ? undefined : { requestPeer };
    const promise = self.updateKey(options);
    assert.ok(promise instanceof Promise);
    assert.strictEqual(await promise, undefined);

    const answered = requestPeer !== false ? 1n : 0n;
    assert.deepStrictEqual(counts(self), [1n, answered]);
    assert.deepStrictEqual(counts(peer), [answered, 1n]);

    // Both directions still carry data, under whichever keys they now use.
    client.send('client after');
    server.send('reply after');
    await Promise.all([serverInbox.until(1), clientInbox.until(1)]);
    assert.deepStrictEqual(serverInbox.received, ['client after']);
    assert.deepStrictEqual(clientInbox.received, ['reply after']);

    assert.deepStrictEqual(pairing.errors, []);
    await client.close();
    await endpoint.close();
  }
}

// Updates both sides start at the same time cross, and both complete.
for (const requestPeer of [true, false]) {
  const pairing = await pair();
  const { endpoint, client, server, clientInbox, serverInbox } = pairing;
  await Promise.all([
    client.updateKey({ requestPeer }),
    server.updateKey({ requestPeer }),
  ]);
  await quiesce(server, clientInbox);
  await quiesce(client, serverInbox);
  // With requestPeer each side also answers the other's request.
  const each = requestPeer ? [2n, 2n] : [1n, 1n];
  assert.deepStrictEqual(counts(client), each);
  assert.deepStrictEqual(counts(server), each);
  assert.deepStrictEqual(pairing.errors, []);
  await client.close();
  await endpoint.close();
}

// Repeated updates, with data sent in both directions while each one is in
// flight, the two sides taking turns to start one. OpenSSL will not write
// application data between sending a KeyUpdate and processing its ACK, so
// the initiator's send() is held until then; the peer's may be too, while it
// waits on the ACK for its answer. Everything arrives, once and in order.
{
  const pairing = await pair();
  const { endpoint, client, server, clientInbox, serverInbox } = pairing;
  const ROUNDS = 8;
  const toServer = [];
  const toClient = [];
  const before = client.stats.messagesSent;
  for (let i = 0; i < ROUNDS; i++) {
    const initiator = i % 2 === 0 ? client : server;
    const promise = initiator.updateKey({ requestPeer: i % 4 < 2 });
    for (let j = 0; j < 3; j++) {
      const up = `c${i}.${j}`;
      const down = `s${i}.${j}`;
      assert.strictEqual(client.send(up), up.length);
      assert.strictEqual(server.send(down), down.length);
      toServer.push(up);
      toClient.push(down);
    }
    await promise;
    const peer = initiator === client ? server : client;
    await quiesce(peer, initiator === client ? clientInbox : serverInbox);
  }
  await Promise.all([
    serverInbox.until(toServer.length),
    clientInbox.until(toClient.length),
  ]);
  assert.deepStrictEqual(serverInbox.received, toServer);
  assert.deepStrictEqual(clientInbox.received, toClient);
  // Held data is counted when it is actually written. The client was the
  // peer in half the rounds, and sent a quiesce message in each.
  assert.strictEqual(client.stats.messagesSent - before,
                     BigInt(toServer.length + ROUNDS / 2));

  // Each side started four updates and answered two: rounds 0, 1, 4 and 5
  // requested the peer's.
  assert.deepStrictEqual(counts(client), [6n, 6n]);
  assert.deepStrictEqual(counts(server), [6n, 6n]);
  assert.strictEqual(client.stats.toJSON().keyUpdatesSent, '6');
  assert.strictEqual(server.stats.toJSON().keyUpdatesReceived, '6');

  assert.deepStrictEqual(pairing.errors, []);
  await client.close();
  await endpoint.close();
}

// One update at a time: until the promise settles another call throws.
{
  const { endpoint, client, server } = await pair();
  const first = client.updateKey();
  assert.throws(() => client.updateKey(), {
    code: 'ERR_INVALID_STATE',
    message: /awaiting acknowledgement/,
  });
  await first;
  // Settled, so the next one is accepted. The first requested the server's
  // update, which has arrived; this one does not request another.
  await client.updateKey({ requestPeer: false });
  assert.deepStrictEqual(counts(client), [2n, 1n]);
  assert.deepStrictEqual(counts(server), [1n, 2n]);
  await client.close();
  await endpoint.close();
}

// The exporter secret is derived once from the master secret and is not
// changed by a KeyUpdate, so exported keying material -- DTLS-SRTP keys, for
// instance -- stays the same.
{
  const { endpoint, client, server, clientInbox } = await pair();
  const label = 'EXPERIMENTAL-key-update';
  const exported = client.exportKeyingMaterial(32, label);
  assert.deepStrictEqual(server.exportKeyingMaterial(32, label), exported);
  await client.updateKey();
  await quiesce(server, clientInbox);
  await client.updateKey({ requestPeer: false });
  assert.deepStrictEqual(client.exportKeyingMaterial(32, label), exported);
  assert.deepStrictEqual(server.exportKeyingMaterial(32, label), exported);
  await client.close();
  await endpoint.close();
}

// Each update logs the next generation of traffic secret, on both sides:
// the sender as it changes its sending keys and the receiver as it changes
// its receiving keys. OpenSSL labels every generation after the first
// CLIENT_TRAFFIC_SECRET_N or SERVER_TRAFFIC_SECRET_N, without a number.
{
  const serverLines = [];
  const clientLines = [];
  const { endpoint, client } = await pair(V13, (session) => {
    session.onkeylog = (line) => serverLines.push(line);
  });
  client.onkeylog = (line) => clientLines.push(line);
  // One generation of the client's sending keys, then one of each side's,
  // then one more of the client's.
  await client.updateKey({ requestPeer: false });
  await client.updateKey();
  await client.updateKey({ requestPeer: false });

  const secrets = (lines, label) => lines
    .map((line) => line.split(' '))
    .filter(([l]) => l === label)
    .map(([, , secret]) => secret);
  const clientSecrets = secrets(clientLines, 'CLIENT_TRAFFIC_SECRET_N');
  const serverSecrets = secrets(clientLines, 'SERVER_TRAFFIC_SECRET_N');
  assert.strictEqual(clientSecrets.length, 3);
  assert.strictEqual(serverSecrets.length, 1);
  // Both peers derived the same secrets.
  assert.deepStrictEqual(
    secrets(serverLines, 'CLIENT_TRAFFIC_SECRET_N'), clientSecrets);
  assert.deepStrictEqual(
    secrets(serverLines, 'SERVER_TRAFFIC_SECRET_N'), serverSecrets);
  // And each generation is a new one. The client's first generation was
  // logged during the handshake, before this listener was attached, so it
  // is compared through the server's log.
  const first = secrets(serverLines, 'CLIENT_TRAFFIC_SECRET_0');
  assert.strictEqual(first.length, 1);
  assert.strictEqual(new Set([...first, ...clientSecrets]).size, 4);
  await client.close();
  await endpoint.close();
}

// A lost KeyUpdate is retransmitted on the DTLS timer, and so is a lost
// answer to one. The client talks to the server through a relay that drops
// the next datagram in the chosen direction once told to: after the session
// has settled, the next one the client sends is its KeyUpdate, and the
// second the server sends is its answering KeyUpdate (after the ACK).
for (const [direction, skip] of [['toServer', 0], ['toClient', 1]]) {
  const relay = dgram.createSocket('udp4');
  const drop = { toServer: -1, toClient: -1 };
  const serverSession = Promise.withResolvers();
  const endpoint = listen((session) => serverSession.resolve(session), {
    host: HOST, port: 0, cert, key, ...V13,
  });
  const back = dgram.createSocket('udp4');
  let clientAddress;
  relay.on('message', (msg, rinfo) => {
    clientAddress = rinfo;
    if (drop.toServer-- === 0) return;
    back.send(msg, endpoint.address.port, HOST);
  });
  back.on('message', (msg) => {
    if (drop.toClient-- === 0) return;
    relay.send(msg, clientAddress.port, clientAddress.address);
  });
  relay.bind(0, HOST);
  back.bind(0, HOST);
  await Promise.all([once(relay, 'listening'), once(back, 'listening')]);

  const client = connect(HOST, relay.address().port, {
    rejectUnauthorized: false, ...V13,
  });
  const tickets = Promise.withResolvers();
  let ticketCount = 0;
  client.onsessionticket = () => {
    if (++ticketCount === 2) tickets.resolve();
  };
  await client.opened;
  const server = await serverSession.promise;
  const serverInbox = inbox(server);
  await tickets.promise;
  client.send('settle');
  await serverInbox.until(1);

  const resender = direction === 'toServer' ? client : server;
  const retransmits = resender.stats.retransmitCount;
  drop[direction] = skip;
  await client.updateKey();
  assert.ok(resender.stats.retransmitCount > retransmits);
  // Sent once as far as the stats are concerned.
  assert.deepStrictEqual(counts(client), [1n, 1n]);
  assert.deepStrictEqual(counts(server), [1n, 1n]);

  client.send('after');
  await serverInbox.until(2);
  assert.deepStrictEqual(serverInbox.received, ['settle', 'after']);
  await client.close();
  await endpoint.close();
  relay.close();
  back.close();
}

// The client's ACK of the server's answer can be lost, leaving the server
// waiting for it when the client's next KeyUpdate arrives. The relay drops
// the client's first datagram after the server's answer, which is that ACK,
// and the client starts another update straight away. The second case drops
// that KeyUpdate as well, so it is retransmitted.
for (const dropKeyUpdate of [false, true]) {
  const relay = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  const serverSession = Promise.withResolvers();
  const endpoint = listen((session) => serverSession.resolve(session), {
    host: HOST, port: 0, cert, key, ...V13,
  });
  // 0: forward everything. 1: count the server's datagrams; the second is
  // its answering KeyUpdate. 2: drop the client's next datagram (and the
  // one after that too for dropKeyUpdate).
  let stage = 0;
  let fromServer = 0;
  let toDrop = dropKeyUpdate ? 2 : 1;
  let clientAddress;
  relay.on('message', (msg, rinfo) => {
    clientAddress = rinfo;
    if (stage === 2 && toDrop > 0) {
      toDrop--;
      return;
    }
    back.send(msg, endpoint.address.port, HOST);
  });
  back.on('message', (msg) => {
    if (stage === 1 && ++fromServer === 2) stage = 2;
    relay.send(msg, clientAddress.port, clientAddress.address);
  });
  relay.bind(0, HOST);
  back.bind(0, HOST);
  await Promise.all([once(relay, 'listening'), once(back, 'listening')]);

  const client = connect(HOST, relay.address().port, {
    rejectUnauthorized: false, ...V13,
  });
  const tickets = Promise.withResolvers();
  let ticketCount = 0;
  client.onsessionticket = () => {
    if (++ticketCount === 2) tickets.resolve();
  };
  await client.opened;
  const server = await serverSession.promise;
  const serverInbox = inbox(server);
  await tickets.promise;
  client.send('settle');
  await serverInbox.until(1);
  const errors = [];
  client.onerror = server.onerror = (error) => errors.push(error);

  stage = 1;
  await client.updateKey();
  await client.updateKey();
  client.send('after');
  await serverInbox.until(2);
  assert.strictEqual(toDrop, 0);
  assert.deepStrictEqual(serverInbox.received, ['settle', 'after']);
  assert.deepStrictEqual(errors, []);
  assert.deepStrictEqual(counts(client), [2n, 2n]);
  assert.deepStrictEqual(counts(server), [2n, 2n]);
  await client.close();
  await endpoint.close();
  relay.close();
  back.close();
}

// A client that updates its keys as soon as `opened` settles, before the
// server's tickets have arrived, keeps resending a lost KeyUpdate while it
// reads the first. The relay holds that ticket back and drops the client's
// KeyUpdate, then lets the ticket through. The server sends the second once
// the first has been acknowledged.
for (const requestPeer of [false, true]) {
  const relay = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  const serverSession = Promise.withResolvers();
  const endpoint = listen((session) => serverSession.resolve(session), {
    host: HOST, port: 0, cert, key, ...V13,
  });
  // The client's Finished is its first datagram under the handshake keys
  // (a unified header with epoch bits 2). The server's next datagram is its
  // ACK, which completes the client's handshake; what follows it (the
  // first ticket) is held until the client's next datagram, its KeyUpdate, has
  // been dropped.
  let stage = 0;
  const held = [];
  let clientAddress;
  const toClient = (msg) =>
    relay.send(msg, clientAddress.port, clientAddress.address);
  relay.on('message', (msg, rinfo) => {
    clientAddress = rinfo;
    if (stage === 0 && (msg[0] & 0xe3) === 0x22) stage = 1;
    if (stage === 3) {
      stage = 4;
      for (const m of held) toClient(m);
      return;
    }
    back.send(msg, endpoint.address.port, HOST);
  });
  back.on('message', (msg) => {
    if (stage === 1) {
      stage = 2;
    } else if (stage === 2 || stage === 3) {
      stage = 3;
      held.push(msg);
      return;
    }
    toClient(msg);
  });
  relay.bind(0, HOST);
  back.bind(0, HOST);
  await Promise.all([once(relay, 'listening'), once(back, 'listening')]);

  const client = connect(HOST, relay.address().port, {
    rejectUnauthorized: false, ...V13,
  });
  const tickets = Promise.withResolvers();
  let ticketCount = 0;
  client.onsessionticket = () => {
    if (++ticketCount === 2) tickets.resolve();
  };
  await client.opened;
  const promise = client.updateKey({ requestPeer });
  const server = await serverSession.promise;
  const serverInbox = inbox(server);
  const errors = [];
  client.onerror = server.onerror = (error) => errors.push(error);
  await promise;
  // The scenario happened: the KeyUpdate was dropped and the first ticket
  // was read while it was outstanding.
  assert.strictEqual(stage, 4);
  assert.strictEqual(held.length, 1);
  await tickets.promise;

  client.send('after');
  await serverInbox.until(1);
  assert.deepStrictEqual(serverInbox.received, ['after']);
  assert.deepStrictEqual(errors, []);
  // The retransmitted KeyUpdate, and with requestPeer the server's answer.
  const [sent, received] = requestPeer ? [1n, 1n] : [1n, 0n];
  assert.deepStrictEqual(counts(client), [sent, received]);
  assert.deepStrictEqual(counts(server), [received, sent]);
  await client.close();
  await endpoint.close();
  relay.close();
  back.close();
}

// Closing while an update awaits its ACK rejects its promise.
{
  const { endpoint, client } = await pair();
  const promise = client.updateKey();
  client.close();
  await assert.rejects(promise, {
    code: 'ERR_INVALID_STATE',
    message: /before the key update was acknowledged/,
  });
  await endpoint.close();
}

// DTLS 1.2 has no KeyUpdate, and renegotiation is not supported.
{
  const { endpoint, client, server } = await pair(V12);
  for (const session of [client, server]) {
    assert.throws(() => session.updateKey(), {
      code: 'ERR_INVALID_STATE',
      message: /require DTLS 1\.3/,
    });
    assert.deepStrictEqual(counts(session), [0n, 0n]);
  }
  // The session is unaffected.
  const serverInbox = inbox(server);
  client.send('still open');
  await serverInbox.until(1);
  await client.close();
  await endpoint.close();
}

// State and argument errors.
for (const versions of [V12, V13]) {
  const endpoint = listen(mustCall(), {
    host: HOST, port: 0, cert, key, ...versions,
  });
  const client = connect(HOST, endpoint.address.port, {
    rejectUnauthorized: false, ...versions,
  });
  assert.throws(() => client.updateKey(), {
    code: 'ERR_INVALID_STATE',
    message: /before the handshake completes/,
  });
  await client.opened;
  for (const options of [null, 'yes', 1]) {
    assert.throws(() => client.updateKey(options), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
  }
  for (const requestPeer of [null, 1, 'true']) {
    assert.throws(() => client.updateKey({ requestPeer }), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
  }
  await client.close();
  assert.throws(() => client.updateKey(), {
    code: 'ERR_INVALID_STATE',
    message: /destroyed/,
  });
  await endpoint.close();
}

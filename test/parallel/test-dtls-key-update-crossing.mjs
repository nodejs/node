// Flags: --experimental-dtls --no-warnings --expose-internals

// Test: a DTLS 1.3 server's automatic key update, which it starts near the
// integrity limit on what it receives.
//
// * One that crosses a KeyUpdate from the client fails the session promptly
//   and says why, rather than leaving it unable to read anything until the
//   retransmissions run out. OpenSSL moves to its new sending keys as soon
//   as it has sent a KeyUpdate, so a client whose KeyUpdate crosses the
//   server's acknowledges the server's with keys the server cannot read
//   until it has taken the client's KeyUpdate, which it cannot do while it
//   waits for that ACK.
// * One whose ACK and answer are lost is not mistaken for that: the client
//   resends its answering KeyUpdate behind a copy of its ACK, which the
//   server can read.
//
// The relay forges records to bring the server to its update point.

import { hasCrypto, skip, mustCall } from '../common/index.mjs';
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
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// Messages are this long, so the relay can tell a datagram carrying one
// from the handshake records, ACKs and KeyUpdates, all shorter.
const PAYLOAD = 200;
const message = (n) => `${n}`.padEnd(PAYLOAD, '.');

// The server's integrity limit for the test. It starts its update at half
// of it, so setup() forges one record fewer than that. Until the server
// notices the crossing it may reject up to the other half before failing at
// the limit instead; under heavy load it has been seen to reject five.
const LIMIT = 32;
const FORGED = LIMIT / 2 - 1;

// A copy of a datagram with the last byte of its tag changed: it reaches
// decryption, since its record number has not been seen, and fails there.
function forge(msg) {
  const copy = Buffer.from(msg);
  copy[copy.length - 1] ^= 0x01;
  return copy;
}

// A client and server through a relay. `relay.toClient` and
// `relay.toServer`, if set, see each datagram first and return false to
// keep it from going on. FORGED records have been forged when this
// returns, one short of the server's update.
async function setup() {
  const serverSession = Promise.withResolvers();
  const endpoint = listen(mustCall((session) => {
    serverSession.resolve(session);
  }), { cert, key, host: HOST, port: 0, ...V13 });
  const { port } = endpoint.address;

  const relay = { forging: false, toClient: null, toServer: null };
  const front = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  let clientAddress;
  relay.sendToServer = (msg) => back.send(msg, port, HOST);
  front.on('message', (msg, rinfo) => {
    clientAddress = rinfo;
    if (relay.toServer?.(msg) === false) return;
    if (relay.forging && msg.length > PAYLOAD) {
      relay.sendToServer(forge(msg));
    }
    relay.sendToServer(msg);
  });
  back.on('message', (msg) => {
    if (relay.toClient?.(msg) === false) return;
    front.send(msg, clientAddress.port, clientAddress.address);
  });
  front.bind(0, HOST);
  back.bind(0, HOST);
  await Promise.all([once(front, 'listening'), once(back, 'listening')]);

  const client = connect(HOST, front.address().port, {
    rejectUnauthorized: false, ...V13,
  });
  const tickets = Promise.withResolvers();
  let ticketCount = 0;
  client.onsessionticket = () => {
    if (++ticketCount === 2) tickets.resolve();
  };
  await client.opened;
  const server = await serverSession.promise;
  await tickets.promise;

  const received = [];
  let arrived;
  server.onmessage = (data) => {
    received.push(`${data}`);
    arrived?.();
  };
  const until = (count) => new Promise((resolve) => {
    arrived = () => received.length >= count && resolve();
    arrived();
  });

  relay.forging = true;
  for (let i = 0; i < FORGED; i++) {
    client.send(message(i));
    await until(i + 1);
  }
  relay.forging = false;
  assert.strictEqual(server.stats.keyUpdatesSent, 0n);

  const close = async () => {
    await endpoint.close();
    front.close();
    back.close();
  };
  return { client, server, relay, until, close };
}

setAeadLimitsForTesting(0, LIMIT);
try {
  // Crossing. The next message and the client's KeyUpdate are held. A
  // forged copy of the message goes first, which makes the server start its
  // update; the held datagrams follow once the server's KeyUpdate is out.
  {
    const { client, server, relay, close } = await setup();
    const held = [];
    const heldBoth = Promise.withResolvers();
    relay.toServer = (msg) => {
      held.push(msg);
      if (held.length === 2) heldBoth.resolve();
      return false;
    };
    client.send(message(FORGED));
    client.updateKey().catch(() => {});
    await heldBoth.promise;
    assert(held[0].length > PAYLOAD);
    relay.toServer = null;
    relay.toClient = () => {
      relay.toClient = null;
      for (const datagram of held) relay.sendToServer(datagram);
    };
    relay.sendToServer(forge(held[0]));

    const failed = Promise.withResolvers();
    server.onerror = mustCall((error) => failed.resolve(error));
    const error = await failed.promise;
    assert.strictEqual(error.code, 'ERR_INVALID_STATE');
    assert.match(error.message, /DTLS key updates crossed/);
    assert.strictEqual(server.stats.keyUpdatesSent, 1n);
    assert.strictEqual(server.stats.keyUpdatesReceived, 0n);
    client.destroy();
    await close();
  }

  // Lost ACKs. The next message goes with a forged copy ahead of it, and
  // the server starts its update. The client's first two datagrams after
  // that are lost: its ACK, and its answering KeyUpdate behind a copy of the
  // ACK. Retransmission gets the update through, and the server does not
  // take the losses for a crossing.
  {
    const { client, server, relay, until, close } = await setup();
    server.onerror = mustCall(0);
    client.onerror = mustCall(0);
    relay.toClient = () => {
      relay.toClient = null;
      let lost = 0;
      relay.toServer = () => {
        if (++lost === 2) relay.toServer = null;
        return false;
      };
    };
    relay.forging = true;
    client.send(message(FORGED));
    await until(FORGED + 1);
    relay.forging = false;
    // The client's own update waits until the server has acknowledged the
    // client's answer to the server's, and then completes.
    await client.updateKey({ requestPeer: false });
    assert.strictEqual(server.stats.keyUpdatesSent, 1n);
    assert.strictEqual(server.stats.keyUpdatesReceived, 2n);
    client.send('after');
    await until(FORGED + 2);
    await client.close();
    await close();
  }
} finally {
  setAeadLimitsForTesting(0, 0);
}

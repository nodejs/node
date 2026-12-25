// Flags: --experimental-dtls --no-warnings

// Test: a DTLS 1.3 client reports every session ticket it receives, each a
// session that can be resumed, whatever order the server's ACK of the
// client's Finished and its tickets arrive in. OpenSSL completes the
// client's handshake on a ticket too, and then marks the session of that
// ticket as not resumable, so the client keeps its own copy.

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
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// The server's first datagrams in epoch 3, whose low bits are in the first
// byte of the unified header, are the ACK (0) and the two tickets (1 and 2).
// The relay holds them until it has all three and then sends the client
// those in `order`; one left out is lost. The order 2, 0, 1 is not here: it
// makes OpenSSL discard a ticket it then acknowledges, which is described in
// dtls.md under Known issues.
async function test(order) {
  const serverSessions = [];
  const endpoint = listen((session) => serverSessions.push(session), {
    cert, key, host: HOST, port: 0, ...V13,
  });
  const { port } = endpoint.address;

  const relay = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  let clientPort;
  let held = [];
  relay.on('message', (msg, rinfo) => {
    clientPort = rinfo.port;
    back.send(msg, port, HOST);
  });
  back.on('message', (msg) => {
    if (held === undefined || (msg[0] & 0xe3) !== 0x23) {
      relay.send(msg, clientPort, HOST);
      return;
    }
    held.push(msg);
    if (held.length === 3) {
      for (const index of order) relay.send(held[index], clientPort, HOST);
      held = undefined;
    }
  });
  relay.bind(0, HOST);
  back.bind(0, HOST);
  await Promise.all([once(relay, 'listening'), once(back, 'listening')]);

  const client = connect(HOST, relay.address().port, {
    rejectUnauthorized: false, servername: 'agent1', ...V13,
  });
  const tickets = [];
  const both = Promise.withResolvers();
  client.onsessionticket = mustCall((ticket) => {
    // The documented equivalence, for each of several read in one pass.
    assert.deepStrictEqual(client.session, ticket);
    tickets.push(ticket);
    if (tickets.length === 2) both.resolve();
  }, 2);
  await client.opened;
  await both.promise;
  assert.notDeepStrictEqual(tickets[0], tickets[1]);
  assert.deepStrictEqual(client.session, tickets[1]);

  for (const session of tickets) {
    const resumed = connect(HOST, port, {
      rejectUnauthorized: false, servername: 'agent1', session, ...V13,
    });
    await resumed.opened;
    assert.strictEqual(resumed.reused, true);
    await serverSessions.at(-1).opened;
    await resumed.close();
  }

  await client.close();
  await endpoint.close();
  relay.close();
  back.close();
}

await Promise.all([
  [0, 1, 2],
  [0, 2, 1],
  [1, 0, 2],
  [1, 2, 0],
  [2, 1, 0],
  [1, 2],
  [2, 1],
  [1],
  [2],
].map(test));

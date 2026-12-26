// Flags: --experimental-dtls --no-warnings

// Test: a DTLS 1.3 client reports every session ticket it receives, each a
// session that can be resumed, whatever order the server's ACK of the
// client's Finished and its tickets arrive in. OpenSSL completes the
// client's handshake on a ticket too, and then marks the session of that
// ticket as not resumable, so the client keeps its own copy.
//
// Also that a server sends its second ticket only once the first has been
// acknowledged. Sent together, as OpenSSL's s_server does, the second can
// overtake both the ACK and the first, and OpenSSL's client then discards
// it; see test/known_issues/test-dtls-ticket-overtakes-ack.mjs.

import { hasCrypto, mustCall, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import { spawn } from 'node:child_process';
import dgram from 'node:dgram';
import { once } from 'node:events';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { connect, listen } = await import('node:dtls');
const { default: { opensslCli } } = await import('../common/crypto.js');

const HOST = '127.0.0.1';
const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// A record under the application keys, epoch 3, whose low bits are in the
// first byte of the unified header.
const isEpoch3 = (msg) => (msg[0] & 0xe3) === 0x23;

// Connects a client to `port` through a relay. The relay holds the server's
// first `count` datagrams in epoch 3, the ACK (0) and the tickets sent with
// it (1 and up), until it has them all, and then sends the client those in
// `order`; one left out is lost. Settles once the client has two tickets.
async function connectThroughRelay(port, count, order) {
  const relay = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  let clientPort;
  let held = [];
  let clientAnswered = false;
  // How many datagrams the server sent before the client's first in epoch 3,
  // which acknowledges a ticket.
  let unanswered = 0;
  relay.on('message', (msg, rinfo) => {
    clientPort = rinfo.port;
    if (isEpoch3(msg)) clientAnswered = true;
    back.send(msg, port, HOST);
  });
  back.on('message', (msg) => {
    if (isEpoch3(msg) && !clientAnswered) unanswered++;
    if (held === undefined || !isEpoch3(msg)) {
      relay.send(msg, clientPort, HOST);
      return;
    }
    held.push(msg);
    if (held.length === count) {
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

  const close = async () => {
    await client.close();
    relay.close();
    back.close();
  };
  return { client, tickets, unanswered, close };
}

async function testNodeServer(order) {
  const serverSessions = [];
  const endpoint = listen((session) => serverSessions.push(session), {
    cert, key, host: HOST, port: 0, ...V13,
  });
  const { port } = endpoint.address;
  const { client, tickets, unanswered, close } =
    await connectThroughRelay(port, 2, order);

  // The ACK and one ticket, unless the server has sent something again.
  if (serverSessions[0].stats.retransmitCount === 0n) {
    assert.strictEqual(unanswered, 2);
  }

  for (const session of tickets) {
    const resumed = connect(HOST, port, {
      rejectUnauthorized: false, servername: 'agent1', session, ...V13,
    });
    // One ticket after a resumption.
    const ticket = Promise.withResolvers();
    resumed.onsessionticket = mustCall(ticket.resolve);
    await resumed.opened;
    assert.strictEqual(resumed.reused, true);
    await ticket.promise;
    // Both directions of a key update, so everything the server sent before
    // it has been read.
    await resumed.updateKey();
    await resumed.close();
  }

  // Nothing is missing from the handshake messages of either side.
  await client.updateKey();
  await close();
  await endpoint.close();
}

async function testOpenSSLServer(order) {
  // The MTU keeps each ticket in one datagram.
  const server = spawn(opensslCli, [
    's_server', '-dtls1_3', '-accept', `${HOST}:0`,
    '-num_tickets', '2', '-mtu', '1400',
    '-cert', fixtures.path('keys/agent1-cert.pem'),
    '-key', fixtures.path('keys/agent1-key.pem'),
  ], { stdio: ['pipe', 'pipe', 'inherit'] });
  const exited = once(server, 'exit');
  const ready = Promise.withResolvers();
  let output = '';
  server.stdout.on('data', (chunk) => {
    output += chunk;
    const match = /ACCEPT .*:(\d+)\s/.exec(output);
    if (match !== null) ready.resolve(Number(match[1]));
  });
  const { close } = await connectThroughRelay(await ready.promise, 3, order);
  await close();
  server.kill();
  await exited;
}

await Promise.all([[0, 1], [1, 0], [0], [1]].map(testNodeServer));

// The orders two tickets sent together can arrive in, other than 2, 0, 1.
// The command of another OpenSSL than Node.js was built with may not support
// DTLS 1.3.
if (opensslCli && !process.config.variables.node_shared_openssl) {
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
  ].map(testOpenSSLServer));
}

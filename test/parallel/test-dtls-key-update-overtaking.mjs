// Flags: --experimental-dtls --no-warnings

// Test: a DTLS 1.3 server that has answered a client's update_requested
// KeyUpdate with its own takes a KeyUpdate from the client that arrives
// before the client's ACK of that answer. A relay holds the ACK back until
// the client's next KeyUpdate has gone past it.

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

const { listen, connect } = await import('node:dtls');

const HOST = '127.0.0.1';
const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// A UDP relay between the client and `server`. `onClient` returns the
// datagrams to send in place of the one it is given.
async function relay(server, onClient) {
  const front = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  let client;
  front.on('message', (msg, rinfo) => {
    client = rinfo;
    for (const out of onClient(msg)) back.send(out, server.address.port, HOST);
  });
  back.on('message', (msg) => front.send(msg, client.port, client.address));
  front.bind(0, HOST);
  back.bind(0, HOST);
  await Promise.all([once(front, 'listening'), once(back, 'listening')]);
  return {
    port: front.address().port,
    close() {
      front.close();
      back.close();
    },
  };
}

const serverSession = Promise.withResolvers();
const endpoint = listen(mustCall((session) => {
  serverSession.resolve(session);
}), { cert, key, host: HOST, port: 0, ...V13 });

// Armed once the client has the server's answer, which it reports to its key
// log as it takes the server's new keys. The next datagram it sends is its
// ACK of the answer; the one after, its next KeyUpdate.
let armed = false;
let ack;
let swapped = false;
const proxy = await relay(endpoint, (datagram) => {
  if (!armed || swapped) return [datagram];
  if (ack === undefined) {
    ack = datagram;
    return [];
  }
  swapped = true;
  return [datagram, ack];
});

const client = connect(HOST, proxy.port, { rejectUnauthorized: false, ...V13 });
client.onerror = mustCall(0);
const tickets = Promise.withResolvers();
let ticketCount = 0;
client.onsessionticket = () => {
  if (++ticketCount === 2) tickets.resolve();
};
client.onkeylog = (line) => {
  if (`${line}`.startsWith('SERVER_TRAFFIC_SECRET_N ')) armed = true;
};
await client.opened;
const server = await serverSession.promise;
server.onerror = mustCall(0);
await tickets.promise;

await client.updateKey({ requestPeer: true });
await client.updateKey({ requestPeer: false });
assert.strictEqual(swapped, true);

// Both directions still work on the new keys.
const received = Promise.withResolvers();
server.onmessage = (data) => {
  server.send(data);
};
client.onmessage = (data) => received.resolve(`${data}`);
client.send('after');
assert.strictEqual(await received.promise, 'after');
assert.strictEqual(server.stats.keyUpdatesReceived, 2n);
assert.strictEqual(server.stats.keyUpdatesSent, 1n);

await client.close();
await endpoint.close();
proxy.close();

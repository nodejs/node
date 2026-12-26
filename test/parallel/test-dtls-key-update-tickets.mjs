// Flags: --experimental-dtls --no-warnings

// Test: a DTLS 1.3 client that updates its keys as soon as `opened` settles,
// while the server's first session ticket is lost, still gets both tickets,
// and the update completes.
//
// The client takes the server's handshake messages in order, so with
// requestPeer it cannot read the server's answering KeyUpdate before the
// server has resent the ticket, and the server does not send the second
// ticket before the first has been acknowledged. The server must
// therefore go on resending it after it has read the client's KeyUpdate.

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

const HOST = '127.0.0.1';
const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// A record with a unified header (RFC 9147 section 4) protected with the
// keys of epoch `epoch`, as far as the two bits of it the header carries.
const inEpoch = (datagram, epoch) =>
  (datagram[0] & 0xe0) === 0x20 && (datagram[0] & 0x03) === (epoch & 0x03);

for (const requestPeer of [true, false]) {
  const serverSession = Promise.withResolvers();
  const endpoint = listen(mustCall((session) => {
    serverSession.resolve(session);
  }), { cert, key, host: HOST, port: 0, ...V13 });
  const { port } = endpoint.address;

  // The relay loses the first ticket: the first datagram of more than a few
  // bytes the server sends with its application keys (epoch 3) once the
  // client has sent its Finished (epoch 2). The server's ACK of the Finished
  // goes before it and is much shorter.
  const front = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  let clientAddress;
  let finished = false;
  let lost;
  front.on('message', (msg, rinfo) => {
    clientAddress = rinfo;
    if (inEpoch(msg, 2)) finished = true;
    back.send(msg, port, HOST);
  });
  back.on('message', (msg) => {
    if (finished && !lost && inEpoch(msg, 3) && msg.length > 100) {
      lost = msg;
      return;
    }
    front.send(msg, clientAddress.port, clientAddress.address);
  });
  front.bind(0, HOST);
  back.bind(0, HOST);
  await Promise.all([once(front, 'listening'), once(back, 'listening')]);

  const client = connect(HOST, front.address().port, {
    rejectUnauthorized: false, ...V13,
  });
  client.onerror = mustCall(0);
  const tickets = Promise.withResolvers();
  let ticketCount = 0;
  client.onsessionticket = () => {
    if (++ticketCount === 2) tickets.resolve();
  };
  await client.opened;
  const server = await serverSession.promise;
  server.onerror = mustCall(0);

  await client.updateKey({ requestPeer });
  await tickets.promise;
  assert.ok(lost, 'the relay lost a ticket');
  assert.strictEqual(ticketCount, 2);
  assert.strictEqual(client.stats.keyUpdatesSent, 1n);
  assert.strictEqual(server.stats.keyUpdatesReceived, 1n);
  assert.strictEqual(server.stats.keyUpdatesSent, requestPeer ? 1n : 0n);

  // Both directions still work.
  const toServer = Promise.withResolvers();
  const toClient = Promise.withResolvers();
  server.onmessage = (data) => toServer.resolve(`${data}`);
  client.onmessage = (data) => toClient.resolve(`${data}`);
  client.send('up');
  server.send('down');
  assert.strictEqual(await toServer.promise, 'up');
  assert.strictEqual(await toClient.promise, 'down');

  await client.close();
  await endpoint.close();
  front.close();
  back.close();
}

// Flags: --experimental-dtls --no-warnings

// Test: a DTLS 1.3 key update made as soon as the handshake has completed
// itself completes if the server's ACK of the client's Finished was lost.
//
// The client's `opened` settles all the same, since a session ticket shows
// that the server has the Finished, and the client goes on retransmitting
// the Finished until it is acknowledged. Were the client's KeyUpdate sent
// before that, the server would move to the client's next keys and could no
// longer read the Finished to acknowledge it, and OpenSSL does not install
// the client's new keys while the Finished is unacknowledged. The client
// waits for that ACK before it starts an update or answers the server's.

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

for (const from of ['client', 'server']) {
  for (const requestPeer of [true, false]) {
    const serverSession = Promise.withResolvers();
    const endpoint = listen(mustCall((session) => {
      serverSession.resolve(session);
    }), { cert, key, host: HOST, port: 0, ...V13 });
    const { port } = endpoint.address;

    // The relay loses the first datagram the server sends with its
    // application keys (epoch 3) once the client has sent its Finished
    // (epoch 2): the ACK of the Finished, much shorter than the tickets that
    // follow it.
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
      if (finished && !lost && inEpoch(msg, 3)) {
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
    await client.opened;
    const server = await serverSession.promise;
    server.onerror = mustCall(0);
    await server.opened;
    assert.ok(lost.length < 100, `the relay lost ${lost.length} bytes`);

    const self = from === 'client' ? client : server;
    await self.updateKey({ requestPeer });

    // Both directions still work.
    const toServer = Promise.withResolvers();
    const toClient = Promise.withResolvers();
    server.onmessage = (data) => toServer.resolve(`${data}`);
    client.onmessage = (data) => toClient.resolve(`${data}`);
    client.send('up');
    server.send('down');
    assert.strictEqual(await toServer.promise, 'up');
    assert.strictEqual(await toClient.promise, 'down');
    assert.strictEqual(self.stats.keyUpdatesSent, 1n);
    assert.strictEqual(self.stats.keyUpdatesReceived, requestPeer ? 1n : 0n);

    await client.close();
    await endpoint.close();
    front.close();
    back.close();
  }
}

// Flags: --experimental-dtls --no-warnings

// Test: a DTLS 1.3 server that has answered a client's update_requested
// KeyUpdate with its own survives a KeyUpdate from the client that arrives
// before the client's ACK of that answer.
//
// OpenSSL's server accepts only the ACK while it waits, and would end the
// session with unexpected_message. A Node.js client never sends KeyUpdates in
// that order, but a client of another implementation may (RFC 9147 section
// 8). A relay plays one. The Node.js client acknowledges the server's answer
// at once, then sends its next KeyUpdate behind a copy of that ACK, in one
// datagram. The relay loses the first ACK and swaps the two records of the
// second datagram. The server drops the KeyUpdate, takes the ACK, and takes
// the KeyUpdate when the client retransmits it.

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

// The records of a datagram, split at the length each unified header
// (RFC 9147 section 4) carries. OpenSSL always includes the length.
function records(datagram) {
  const out = [];
  let off = 0;
  while (off < datagram.length) {
    const first = datagram[off];
    assert.strictEqual(first & 0xe0, 0x20);
    assert.ok(first & 0x04);
    const headerLength = 1 + (first & 0x08 ? 2 : 1) + 2;
    const length = datagram.readUInt16BE(off + headerLength - 2);
    out.push(datagram.subarray(off, off + headerLength + length));
    off += headerLength + length;
  }
  return out;
}

// A UDP relay between the client and `server`. `onClient` may return a
// datagram to send in place of the one it is given, or an empty one to lose
// it.
async function relay(server, onClient) {
  const front = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  let client;
  front.on('message', (msg, rinfo) => {
    client = rinfo;
    const out = onClient(msg) ?? msg;
    if (out.length > 0) back.send(out, server.address.port, HOST);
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

for (const ciphers of [
  'TLS_AES_128_GCM_SHA256',
  'TLS_AES_256_GCM_SHA384',
  'TLS_CHACHA20_POLY1305_SHA256',
  'TLS_AES_128_CCM_SHA256',
]) {
  const serverSession = Promise.withResolvers();
  const endpoint = listen(mustCall((session) => {
    serverSession.resolve(session);
  }), { cert, key, host: HOST, port: 0, ciphers, ...V13 });

  // Armed once the client has the server's answer, which it reports to its
  // key log as it takes the server's new keys. The next datagram it sends is
  // its ACK of the answer; the one after, a copy of the ACK and then its next
  // KeyUpdate.
  let armed = false;
  let lost;
  let swapped;
  const proxy = await relay(endpoint, (datagram) => {
    if (!armed || swapped) return;
    const parts = records(datagram);
    if (!lost) {
      lost = parts;
      return Buffer.alloc(0);
    }
    swapped = parts;
    return Buffer.concat(parts.toReversed());
  });

  const client = connect(HOST, proxy.port, {
    rejectUnauthorized: false, ciphers, ...V13,
  });
  client.onkeylog = (line) => {
    if (`${line}`.startsWith('SERVER_TRAFFIC_SECRET_N ')) armed = true;
  };
  await client.opened;
  assert.strictEqual(client.cipher.name, ciphers);
  const server = await serverSession.promise;
  server.onerror = mustCall(0);

  await client.updateKey({ requestPeer: true });
  assert.strictEqual(lost?.length, 1);
  assert.strictEqual(swapped?.length, 2);

  // Both directions still work on the new keys.
  const received = Promise.withResolvers();
  server.onmessage = (data) => {
    server.send(data);
  };
  client.onmessage = (data) => received.resolve(Buffer.from(data));
  client.send(Buffer.from('after'));
  assert.strictEqual((await received.promise).toString(), 'after');
  assert.strictEqual(server.stats.keyUpdatesReceived, 2n);
  assert.strictEqual(server.stats.keyUpdatesSent, 1n);

  await client.close();
  await endpoint.close();
  proxy.close();
}

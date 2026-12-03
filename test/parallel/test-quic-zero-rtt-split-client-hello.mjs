// Flags: --experimental-quic --no-warnings

// Test: 0-RTT data is accepted when the ClientHello spans more than one
// Initial packet. The X25519MLKEM768 key share makes the ClientHello too
// large for one packet, and the 0-RTT packet is coalesced with the last
// Initial packet while the server's handshake is paused for the new
// session callback. A datagram is used because it is not retransmitted.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');

const groups = 'X25519MLKEM768';
const transportParams = { maxDatagramFrameSize: 1200 };

const gotTicket = Promise.withResolvers();
const gotToken = Promise.withResolvers();
const serverGotDatagram = Promise.withResolvers();

let serverSessionCount = 0;
const serverEndpoint = await listen(mustCall((serverSession) => {
  if (++serverSessionCount === 2) {
    serverSession.ondatagram = mustCall((data, early) => {
      serverGotDatagram.resolve({ data: Buffer.from(data), early });
    });
  }
}, 2), { groups, transportParams });

const cs1 = await connect(serverEndpoint.address, {
  groups,
  transportParams,
  onsessionticket: mustCall((ticket) => gotTicket.resolve(ticket)),
  onnewtoken: mustCall((token) => gotToken.resolve(token)),
});
await cs1.opened;
const [sessionTicket, token] =
  await Promise.all([gotTicket.promise, gotToken.promise]);
await cs1.close();

const cs2 = await connect(serverEndpoint.address, {
  groups,
  transportParams,
  sessionTicket,
  token,
});
await cs2.sendDatagram(new Uint8Array([0xCA, 0xFE]));

const info = await cs2.opened;
assert.strictEqual(info.earlyDataAccepted, true);

const { data, early } = await serverGotDatagram.promise;
assert.deepStrictEqual(data, Buffer.from([0xCA, 0xFE]));
assert.strictEqual(early, true);

await cs2.close();
await serverEndpoint.close();

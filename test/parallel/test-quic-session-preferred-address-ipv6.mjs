// Flags: --experimental-quic --no-warnings

// Test: Create two listening ipv6 endpoints, one secondary and one
// preferred. Initiate a connection with the secondary, with
// preferred advertised. Client should automatically migrate
// to the preferred address without interupting data flow.

import { hasQuic, hasIPv6, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';
import * as fixtures from '../common/fixtures.mjs';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

if (!hasIPv6) {
  skip('IPv6 is not supported');
}

const { listen, connect } = await import('../common/quic.mjs');
const { createPrivateKey } = await import('node:crypto');

const allStatusDone = Promise.withResolvers();
const serverGot = Promise.withResolvers();
const serverPathValidated = Promise.withResolvers();
let statusCount = 0;

const handleSession = mustCall(async (serverSession) => {
  await allStatusDone.promise;
  await serverGot.promise;
  await serverSession.close();
});

function assertEqualAddress(addr1, addr2) {
  assert.strictEqual(addr1.address, addr2.address);
  assert.strictEqual(addr1.port, addr2.port);
  assert.strictEqual(addr1.family, addr2.family);
}

const key = createPrivateKey(fixtures.readKey('agent1-key.pem'));
const cert = fixtures.readKey('agent1-cert.pem');

const sessionOptions = {
  ondatagram: mustCall((data) => {
    serverGot.resolve();
  }, 4),
  onpathvalidation: mustCall((result, newLocal, newRemote, oldLocal, oldRemote, preferred) => {
    // The status here can be 'success' or 'aborted' depending on timing.
    // The 'aborted' status only means that path validation is no longer
    // necessary for a number of reasons (usually ngtcp2 received a non-probing
    // packet on the new path).
    assert.notStrictEqual(result, 'failure');
    assertEqualAddress(newLocal, preferredEndpoint.address);
    assertEqualAddress(oldLocal, serverEndpoint.address);
    assertEqualAddress(newRemote, oldRemote);
    // The preferred arg is only passed on client side
    assert.strictEqual(preferred, undefined);
    serverPathValidated.resolve();
  }),
  sni: { '*': { keys: [key], certs: [cert] } },
  alpn: ['quic-test'],
  endpoint: {
    address: {
      address: '::1',
      family: 'ipv6',
    },
    ipv6Only: true,
  },
};

const preferredEndpoint = await listen(handleSession, sessionOptions);
const serverEndpoint = await listen(handleSession, {
  ...sessionOptions,
  transportParams: {
    preferredAddressIpv6: preferredEndpoint.address,
  }
});

console.log(preferredEndpoint.address);
console.log(serverEndpoint.address);

const clientSession = await connect(serverEndpoint.address, {
  // We don't want this endpoint to reuse either of the two listening endpoints.
  reuseEndpoint: false,
  preferredAddressPolicy: 'use',
  transportParams: { maxDatagramFrameSize: 1200 },
  ondatagramstatus: mustCall((id, status) => {
    if (++statusCount >= 4) allStatusDone.resolve();
  }, 4),
  onpathvalidation: mustCall((result, newLocal, newRemote, oldLocal, oldRemote, preferred) => {
    assert.strictEqual(result, 'success');
    assertEqualAddress(newLocal, clientSession.connection.endpoint.address);
    assertEqualAddress(newRemote, preferredEndpoint.address);
    assert.strictEqual(oldLocal, null);
    assert.strictEqual(oldRemote, null);
    assert.strictEqual(preferred, true);
  }),
  endpoint: {
    address: {
      address: '::',
      family: 'ipv6',
    },
  },
  maxDatagramSendAttempts: 100, // While the connection is restablished,
  // all the acknowledgement packets of ngtcp2 are counted as send attempts
  // so either this or a delay, or a change in ngtcp2 interfaces
});
await clientSession.opened;

// Send two datagrams.
clientSession.sendDatagram(new Uint8Array([1]));
clientSession.sendDatagram(new Uint8Array([2]));

await serverPathValidated.promise;

// Send more datagrams after the preferred address migration completes
// To show that data is still flowing after we close the original
// endpoint.
clientSession.sendDatagram(new Uint8Array([3]));
clientSession.sendDatagram(new Uint8Array([4]));

await Promise.all([serverGot.promise, allStatusDone.promise]);

assert.strictEqual(clientSession.stats.datagramsSent, 4n);
assert.ok(clientSession.stats.datagramsAcknowledged >= 1n);

await clientSession.closed;
await serverEndpoint.close();
await preferredEndpoint.close();

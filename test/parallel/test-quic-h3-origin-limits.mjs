// Flags: --experimental-quic --no-warnings

// Test: limits on received HTTP/3 ORIGIN frame entries (RFC 9412).
// An ORIGIN frame has no length limit, so the client keeps at most 256
// entries and 64 KiB of origins from one frame and drops the rest.
// The server advertises one origin per SNI entry.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';
import * as fixtures from '../common/fixtures.mjs';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect, Http3Session } = await import('node:quic');
const { createPrivateKey } = await import('node:crypto');

const key = createPrivateKey(fixtures.readKey('agent1-key.pem'));
const cert = fixtures.readKey('agent1-cert.pem');

const kMaxOrigins = 256;
const kMaxOriginsBytes = 64 * 1024;

async function receiveOrigins(hostnames) {
  const sni = { '*': { keys: [key], certs: [cert] } };
  for (const hostname of hostnames) {
    sni[hostname] = { keys: [key], certs: [cert] };
  }

  const serverEndpoint = await listen(mustCall(), { sni, alpn: ['h3'] });
  const { promise, resolve } = Promise.withResolvers();
  const connection = await connect(serverEndpoint.address, {
    alpn: 'h3',
    // connect() doesn't accept onorigin with autoStart yet (see the TODO in
    // processSessionOptions), so start the Http3Session explicitly.
    autoStart: false,
    // The '*' entry serves this name. (Some of the advertised hostnames
    // are too long to be sent as a server name.)
    servername: 'localhost',
    verifyPeer: 'manual',
  });
  const clientSession = Http3Session.start(connection, {
    onorigin: mustCall(resolve),
  });
  const origins = await promise;
  await clientSession.close();
  await serverEndpoint.close();

  const advertised = new Set(hostnames.map((h) => `https://${h}`));
  for (const origin of origins) {
    assert.ok(advertised.has(origin), `unexpected origin ${origin}`);
  }
  return origins;
}

// More entries than the count limit.
{
  const hostnames = [];
  for (let i = 0; i < kMaxOrigins + 44; i++) {
    hostnames.push(`h${i}.example.com`);
  }
  const origins = await receiveOrigins(hostnames);
  assert.strictEqual(origins.length, kMaxOrigins);
}

// Fewer entries than the count limit, but more bytes than the length limit.
{
  const label = (c) => c.repeat(60);
  const hostnames = [];
  for (let i = 0; i < 250; i++) {
    hostnames.push(
      `${i}${label('a')}.${label('b')}.${label('c')}.${label('d')}.${label('e')}`);
  }
  const origins = await receiveOrigins(hostnames);
  const length = origins.reduce((n, origin) => n + origin.length, 0);
  assert.ok(length <= kMaxOriginsBytes);
  assert.ok(origins.length < hostnames.length);
  // Each origin is about 310 bytes, so the limit is reached past 200.
  assert.ok(origins.length > 200);
}

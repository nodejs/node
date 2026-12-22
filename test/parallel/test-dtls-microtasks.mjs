// Flags: --experimental-dtls --no-warnings

// Test: microtasks queued by a callback that runs inside OpenSSL run as soon
// as the datagram that caused it has been handled.
//
// The keylog, psk and sni callbacks run in the middle of a handshake step, so
// they are called without draining the microtask and tick queues afterwards,
// which could let queued work re-enter the SSL part-way through. What they
// queued used to wait for whatever callback happened to run next -- up to a
// retransmission timeout later -- so a promise resolved in onkeylog could
// take a second to settle. Each callback here queues a microtask and an
// immediate. Immediates run in the event loop's check phase, after the poll
// phase that delivered the datagram, so if the datagram's work was drained
// when it finished, every microtask has run by the time its immediate does.

import { hasCrypto, skip, mustCall } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { connect, listen } = await import('node:dtls');

const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();
const ca = fixtures.readKey('ca1-cert.pem').toString();
const HOST = '127.0.0.1';
const PSK = Buffer.alloc(32, 7);

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// Wraps a callback so that every call queues a microtask and an immediate,
// and records whether the microtask had run when the immediate did.
function probe(name) {
  const late = [];
  const pending = new Set();
  let calls = 0;
  return {
    wrap(fn = () => {}) {
      return function(...args) {
        const call = ++calls;
        let ran = false;
        queueMicrotask(() => { ran = true; });
        const done = Promise.withResolvers();
        pending.add(done.promise);
        setImmediate(() => {
          if (!ran) late.push(`${name} call ${call}`);
          done.resolve();
        });
        return Reflect.apply(fn, this, args);
      };
    },
    async result() {
      await Promise.all(pending);
      return { calls, late };
    },
  };
}

async function check(probed) {
  const { calls, late } = await probed.result();
  assert.ok(calls > 0);
  assert.deepStrictEqual(late, []);
}

for (const versions of [V12, V13]) {
  // Key log lines on both sides, and the server's SNI callback.
  {
    const clientKeylog = probe('client onkeylog');
    const serverKeylog = probe('server onkeylog');
    const sni = probe('sni');
    const server = listen(mustCall((session) => {
      session.onkeylog = serverKeylog.wrap();
    }), {
      cert, key, host: HOST, port: 0, ...versions,
      sni: sni.wrap(() => ({ cert, key })),
    });
    const client = connect(HOST, server.address.port, {
      ca: [ca], servername: 'agent1', ...versions,
    });
    client.onkeylog = clientKeylog.wrap();
    await client.opened;
    await check(clientKeylog);
    await check(sni);
    await client.close();
    await server.close();
    await check(serverKeylog);
  }

  // The server's psk callback, which DTLS 1.3 calls for the first ClientHello
  // before the peer's address is validated, and DTLS 1.2 once the client's
  // key exchange arrives.
  {
    const psk = probe('psk');
    const server = listen(() => {}, {
      host: HOST, port: 0, ...versions,
      psk: psk.wrap((identity) => (identity === 'device' ? PSK : undefined)),
    });
    const client = connect(HOST, server.address.port, {
      psk: { identity: 'device', key: PSK }, ...versions,
    });
    await client.opened;
    await check(psk);
    await client.close();
    await server.close();
  }
}

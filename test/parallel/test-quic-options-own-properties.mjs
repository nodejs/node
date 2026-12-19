// Flags: --experimental-quic --no-warnings

// The native layer reads QUIC options as own data properties only: it never
// walks the prototype chain and never invokes getters, so it cannot be
// re-entered from user code while parsing options.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';
import * as fixtures from '../common/fixtures.mjs';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('node:quic');
const { createPrivateKey } = await import('node:crypto');

const key = createPrivateKey(fixtures.readKey('agent1-key.pem'));
const cert = fixtures.readKey('agent1-cert.pem');

// Transport parameters are forwarded to C++ in an ordinary object that only
// carries the keys the user supplied. Getters for the remaining keys installed
// on Object.prototype must not run.
{
  const names = [
    'initialMaxStreamDataBidiLocal',
    'initialMaxData',
    'maxIdleTimeout',
    'ackDelayExponent',
    'maxAckDelay',
    'maxDatagramFrameSize',
  ];
  const invoked = [];
  for (const name of names) {
    Object.defineProperty(Object.prototype, name, {
      __proto__: null,
      configurable: true,
      get() { invoked.push(name); return 1; },
    });
  }

  try {
    const serverEndpoint = await listen(mustCall(async (session) => {
      await session.opened;
      await session.close();
    }), {
      sni: { '*': { keys: [key], certs: [cert] } },
      alpn: 'quic-test',
      transportParams: { initialMaxStreamsBidi: 10 },
    });

    const clientSession = await connect(serverEndpoint.address, {
      alpn: 'quic-test',
      servername: 'localhost',
      verifyPeer: 'manual',
      transportParams: { initialMaxStreamsBidi: 10 },
    });
    await clientSession.opened;
    await clientSession.close();
    await serverEndpoint.close();
  } finally {
    for (const name of names) delete Object.prototype[name];
  }

  assert.deepStrictEqual(invoked, []);
}

// An accessor element in a certs array is rejected rather than read twice
// (once by the JS validation, once by the native layer).
{
  let reads = 0;
  const certs = [];
  Object.defineProperty(certs, 0, {
    __proto__: null,
    enumerable: true,
    get() { reads++; return cert; },
  });

  await assert.rejects(listen(mustCall(0), {
    sni: { '*': { keys: [key], certs } },
    alpn: 'quic-test',
  }), { code: 'ERR_INVALID_ARG_VALUE' });
  // Only the JS-side validation may observe the element.
  assert.strictEqual(reads, 1);
}

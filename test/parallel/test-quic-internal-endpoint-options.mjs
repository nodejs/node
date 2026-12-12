// Flags: --experimental-quic --no-warnings
import { hasQuic, skip } from '../common/index.mjs';
import assert from 'node:assert';
import { inspect } from 'node:util';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

// Import after the hasQuic check
const { QuicEndpoint } = await import('node:quic');
const { BlockList } = await import('node:net');

// Reject invalid options
['a', null, false, NaN].forEach((i) => {
  assert.throws(() => new QuicEndpoint(i), {
    code: 'ERR_INVALID_ARG_TYPE',
  });
});

// Just Works... using all defaults
new QuicEndpoint();

// Test various option values
const cases = [
  {
    key: 'retryTokenExpiration',
    valid: [
      1, 10, 100, 1000, 10000, 10000n,
    ],
    invalid: [-1, -1n, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'tokenExpiration',
    valid: [
      1, 10, 100, 1000, 10000, 10000n,
    ],
    invalid: [-1, -1n, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'maxConnectionsPerHost',
    valid: [
      0, 1, 10, 100, 1000, 10000, 65535,
    ],
    invalid: [-1, 65536, 1.5, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'maxConnectionsTotal',
    valid: [
      0, 1, 10, 100, 1000, 10000, 65535,
    ],
    invalid: [-1, 65536, 1.5, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'addressLRUSize',
    valid: [
      1, 10, 100, 1000, 10000, 10000n,
    ],
    invalid: [-1, -1n, 0, 0n, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'retryRate',
    valid: [0, 1, 10, 100.5, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'retryBurst',
    valid: [0, 1, 10, 100.5, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'statelessResetRate',
    valid: [0, 1, 10, 100.5, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'statelessResetBurst',
    valid: [0, 1, 10, 100.5, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'versionNegotiationRate',
    valid: [0, 1, 10, 100.5, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'versionNegotiationBurst',
    valid: [0, 1, 10, 100.5, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'immediateCloseRate',
    valid: [0, 1, 10, 100.5, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'immediateCloseBurst',
    valid: [0, 1, 10, 100.5, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'statelessResponseRatePerHost',
    valid: [0, 1, 10, 100.5, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'statelessResponseBurstPerHost',
    valid: [0, 1, 10, 100.5, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'sessionCreationRate',
    valid: [0, 1, 10, 100.5, 1000, Infinity],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'sessionCreationBurst',
    valid: [0, 1, 10, 100.5, 1000, Infinity],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}]
  },
  {
    key: 'blockList',
    valid: [new BlockList()],
    invalid: ['a', 0, null, false, true, {}, [], () => {}]
  },
  {
    key: 'blockListPolicy',
    valid: ['deny', 'allow'],
    invalid: ['invalid', 0, null, false, true, {}, [], () => {}]
  },
  {
    key: 'validateAddress',
    valid: [true, false, 0, 1, 'a'],
    invalid: [],
  },
  {
    key: 'disableStatelessReset',
    valid: [true, false, 0, 1, 'a'],
    invalid: [],
  },
  {
    key: 'ipv6Only',
    valid: [true, false, 0, 1, 'a'],
    invalid: [],
  },
  {
    key: 'udpReceiveBufferSize',
    valid: [0, 1, 2, 3, 4, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}],
  },
  {
    key: 'udpSendBufferSize',
    valid: [0, 1, 2, 3, 4, 1000],
    invalid: [-1, 'a', null, false, true, {}, [], () => {}],
  },
  {
    key: 'udpTTL',
    valid: [0, 1, 2, 3, 4, 255],
    invalid: [-1, 256, 'a', null, false, true, {}, [], () => {}],
  },
  {
    key: 'resetTokenSecret',
    valid: [
      new Uint8Array(16),
      new Uint16Array(8),
      new Uint32Array(4),
    ],
    invalid: [
      'a', null, false, true, {}, [], () => {},
      new Uint8Array(15),
      new Uint8Array(17),
      new ArrayBuffer(16),
    ],
  },
  {
    key: 'tokenSecret',
    valid: [
      new Uint8Array(16),
      new Uint16Array(8),
      new Uint32Array(4),
    ],
    invalid: [
      'a', null, false, true, {}, [], () => {},
      new Uint8Array(15),
      new Uint8Array(17),
      new ArrayBuffer(16),
    ],
  },
  {
    // Unknown options are ignored entirely for any value type
    key: 'ignored',
    valid: ['a', null, false, true, {}, [], () => {}],
    invalid: [],
  },
];

for (const { key, valid, invalid } of cases) {
  for (const value of valid) {
    const options = {};
    options[key] = value;
    new QuicEndpoint(options);
  }

  for (const value of invalid) {
    const options = {};
    options[key] = value;
    assert.throws(() => new QuicEndpoint(options), {
      message: new RegExp(`${RegExp.escape(key)}`),
    }, value);
  }
}

// It can be inspected
const endpoint = new QuicEndpoint({});
assert.strictEqual(typeof inspect(endpoint), 'string');
endpoint.close();
await endpoint.closed;

// Various address forms
new QuicEndpoint({
  address: { host: '127.0.0.1:0' },
});
new QuicEndpoint({
  address: '127.0.0.1:0',
});
assert.throws(() => new QuicEndpoint({ address: 123 }), {
  code: 'ERR_INVALID_ARG_TYPE',
});

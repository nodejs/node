'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const dc = require('diagnostics_channel');
const tls = require('tls');

const messages = [];
dc.subscribe('tls.secureContext.created', (message) => messages.push(message));

{
  tls.createSecureContext();
  assert.strictEqual(messages.length, 1);
  const [message] = messages.splice(0);
  assert.strictEqual(message.minVersion, tls.DEFAULT_MIN_VERSION);
  assert.strictEqual(message.maxVersion, tls.DEFAULT_MAX_VERSION);
  assert.strictEqual(message.ciphers, tls.DEFAULT_CIPHERS);
  assert.strictEqual(message.ecdhCurve, tls.DEFAULT_ECDH_CURVE);
  assert.strictEqual(message.sigalgs, undefined);
}

{
  tls.createSecureContext({
    minVersion: 'TLSv1.3',
    ciphers: 'TLS_AES_256_GCM_SHA384',
    ecdhCurve: 'P-384:P-256',
    sigalgs: 'ecdsa_secp256r1_sha256',
  });
  const [message] = messages.splice(0);
  // The message holds only configuration strings, never the context or keys.
  assert.deepStrictEqual(message, {
    minVersion: 'TLSv1.3',
    maxVersion: tls.DEFAULT_MAX_VERSION,
    ciphers: 'TLS_AES_256_GCM_SHA384',
    ecdhCurve: 'P-384:P-256',
    sigalgs: 'ecdsa_secp256r1_sha256',
  });
}

// The versions reflect the protocol selected by secureProtocol.
{
  tls.createSecureContext({ secureProtocol: 'TLSv1_2_method' });
  const [message] = messages.splice(0);
  assert.strictEqual(message.minVersion, 'TLSv1.2');
  assert.strictEqual(message.maxVersion, 'TLSv1.2');
}

// tls.DEFAULT_ECDH_CURVE is read when the context is created.
{
  const saved = tls.DEFAULT_ECDH_CURVE;
  tls.DEFAULT_ECDH_CURVE = 'P-384';
  try {
    tls.createSecureContext();
  } finally {
    tls.DEFAULT_ECDH_CURVE = saved;
  }
  const [message] = messages.splice(0);
  assert.strictEqual(message.ecdhCurve, 'P-384');
}

// Nothing is published for an invalid configuration.
{
  assert.throws(() => tls.createSecureContext({ ecdhCurve: 'no-such-group' }),
                { code: 'ERR_CRYPTO_OPERATION_FAILED' });
  assert.strictEqual(messages.length, 0);
}

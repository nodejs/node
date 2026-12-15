// Flags: --no-warnings
'use strict';

// crypto.hpke publishes to the 'crypto.asymmetric.operation' channel.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const dc = require('diagnostics_channel');
const { generateKeyPairSync, hpke, randomBytes } = require('crypto');

const messages = [];
dc.subscribe('crypto.asymmetric.operation', (message) => {
  messages.push(message);
});

function expectMessages(fn, expected) {
  messages.length = 0;
  const result = fn();
  assert.deepStrictEqual(
    messages.map(({ api, operation, algorithm, details, stack }) => {
      return { api, operation, algorithm, details, stack };
    }),
    expected.map(([operation, algorithm, details = {}]) => {
      return { api: 'node', operation, algorithm, details, stack: undefined };
    }));
  return result;
}

const suite = { kem: 'P-256', kdf: 'HKDF-SHA256', aead: 'AES-128-GCM' };
const curve = { namedCurve: 'prime256v1' };
const { publicKey, privateKey } = generateKeyPairSync('ec', {
  namedCurve: 'P-256',
});

const { enc, ciphertext } = expectMessages(
  () => hpke.seal(suite, publicKey, 'hello'),
  [['hpke.seal', 'ec', curve]]);
expectMessages(() => hpke.open(suite, privateKey, enc, ciphertext),
               [['hpke.open', 'ec', curve]]);

// Keys that are not KeyObjects are published too.
expectMessages(
  () => hpke.seal(suite, publicKey.export({ format: 'pem', type: 'spki' }),
                  'hello'),
  [['hpke.seal', 'ec', curve]]);
expectMessages(
  () => hpke.open(suite, privateKey.export({ format: 'pem', type: 'pkcs8' }),
                  enc, ciphertext),
  [['hpke.open', 'ec', curve]]);

const sender = expectMessages(() => hpke.createSender(suite, publicKey),
                              [['hpke.createSender', 'ec', curve]]);
const recipient = expectMessages(
  () => hpke.createRecipient(suite, privateKey, sender.enc),
  [['hpke.createRecipient', 'ec', curve]]);

// Operations on a context use the shared secret, not the asymmetric key, and
// are not published.
expectMessages(() => recipient.open(sender.seal('hello')), []);
expectMessages(() => sender.export('', 32), []);

// X25519 is not available with the FIPS provider.
if (hpke.isSupported({ ...suite, kem: 'X25519' })) {
  expectMessages(() => hpke.deriveKeyPair('X25519', randomBytes(32)),
                 [['hpke.deriveKeyPair', 'x25519']]);
}

if (hpke.isSupported({ ...suite, kem: 'MLKEM768-X25519' })) {
  expectMessages(() => hpke.deriveKeyPair('MLKEM768-X25519', randomBytes(32)),
                 [['hpke.deriveKeyPair', 'mlkem768-x25519']]);
}

// Failed operations are not published.
messages.length = 0;
assert.throws(() => hpke.open(suite, privateKey, enc, Buffer.alloc(16)),
              { code: 'ERR_CRYPTO_OPERATION_FAILED' });
assert.strictEqual(messages.length, 0);

// Asynchronous operations publish when they succeed, with the stack of the
// call.
messages.length = 0;
hpke.seal(suite, publicKey, 'hello', common.mustSucceed((result) => {
  assert.strictEqual(messages.length, 1);
  const [message] = messages;
  assert.strictEqual(message.operation, 'hpke.seal');
  assert.strictEqual(message.algorithm, 'ec');
  assert.match(message.stack, /test-diagnostics-channel-crypto-hpke\.js/);

  messages.length = 0;
  hpke.open(suite, privateKey, result.enc, result.ciphertext,
            common.mustSucceed(() => {
              assert.strictEqual(messages.length, 1);
              assert.strictEqual(messages[0].operation, 'hpke.open');
              assert.match(messages[0].stack,
                           /test-diagnostics-channel-crypto-hpke\.js/);

              messages.length = 0;
              hpke.open(suite, privateKey, result.enc, Buffer.alloc(16),
                        common.mustCall((err) => {
                          assert.strictEqual(err.code,
                                             'ERR_CRYPTO_OPERATION_FAILED');
                          assert.strictEqual(messages.length, 0);
                        }));
            }));
}));

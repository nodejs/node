'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const crypto = require('crypto');
const dc = require('diagnostics_channel');
const { hasOpenSSL, isBoringSSL } = require('../common/crypto');

const { subtle } = globalThis.crypto;

const messages = [];
function onMessage(message) {
  messages.push(message);
}
dc.subscribe('crypto.asymmetric.operation', onMessage);

function toMessages(expected, stack) {
  return expected.map(([api, operation, algorithm, details = {}]) =>
    ({ api, operation, algorithm, details, stack }));
}

// Runs a synchronous operation and checks that it published exactly the
// expected messages, without a stack, before returning. The messages hold only
// these fields, never key material.
function expect(fn, ...expected) {
  messages.length = 0;
  const result = fn();
  assert.deepStrictEqual(messages.splice(0), toMessages(expected, undefined));
  return result;
}

// Runs an asynchronous operation and checks that it published nothing from
// the call, and exactly the expected messages once it completed. Each message
// carries the stack of the call, which starts in this file.
async function expectAsync(fn, ...expected) {
  messages.length = 0;
  const promise = fn();
  assert.strictEqual(messages.length, 0);
  const result = await promise;
  const published = messages.splice(0);
  for (const { stack } of published) {
    assert.strictEqual(typeof stack, 'string');
    const frames = stack.split('\n');
    assert.strictEqual(frames[0], 'Error');
    assert(frames[1].includes(__filename), stack);
  }
  assert.deepStrictEqual(published.map((message) => ({ ...message, stack: 0 })),
                         toMessages(expected, 0));
  return result;
}

// Wraps a node:crypto method that takes a callback, so that the method is
// called from this file.
function callback(fn) {
  return new Promise((resolve, reject) => {
    fn((err, ...results) => {
      if (err) reject(err);
      else resolve(results.length > 1 ? results : results[0]);
    });
  });
}

const rsaDetails = { modulusLength: 2048, publicExponent: 65537n };
const p256 = { namedCurve: 'prime256v1' };

const data = Buffer.from('data');

(async () => {
  // node:crypto
  {
    // Key generation reports the asymmetricKeyDetails of the generated key.
    const ec = expect(
      () => crypto.generateKeyPairSync('ec', { namedCurve: 'P-256' }),
      ['node', 'generateKeyPair', 'ec', p256]);
    const rsa = expect(
      () => crypto.generateKeyPairSync('rsa', { modulusLength: 2048 }),
      ['node', 'generateKeyPair', 'rsa', rsaDetails]);
    const ed = expect(
      () => crypto.generateKeyPairSync('ed25519'),
      ['node', 'generateKeyPair', 'ed25519']);

    // KeyObject, PEM and object key arguments all report the key type.
    const ecPem = ec.privateKey.export({ type: 'pkcs8', format: 'pem' });
    const signature = expect(
      () => crypto.sign('sha256', data, ecPem),
      ['node', 'sign', 'ec', p256]);
    expect(
      () => crypto.verify('sha256', data, { key: ec.publicKey }, signature),
      ['node', 'verify', 'ec', p256]);
    expect(() => crypto.sign(null, data, ed.privateKey),
           ['node', 'sign', 'ed25519']);

    const rsaSignature = expect(
      () => crypto.createSign('sha256').update(data).sign(rsa.privateKey),
      ['node', 'sign', 'rsa', rsaDetails]);
    expect(
      () => crypto.createVerify('sha256').update(data)
        .verify(rsa.publicKey, rsaSignature),
      ['node', 'verify', 'rsa', rsaDetails]);

    const encrypted = expect(() => crypto.publicEncrypt(rsa.publicKey, data),
                             ['node', 'publicEncrypt', 'rsa', rsaDetails]);
    expect(() => crypto.privateDecrypt(rsa.privateKey, encrypted),
           ['node', 'privateDecrypt', 'rsa', rsaDetails]);
    const raw = expect(() => crypto.privateEncrypt(rsa.privateKey, data),
                       ['node', 'privateEncrypt', 'rsa', rsaDetails]);
    expect(() => crypto.publicDecrypt(rsa.publicKey, raw),
           ['node', 'publicDecrypt', 'rsa', rsaDetails]);

    const peer = crypto.generateKeyPairSync('ec', { namedCurve: 'P-256' });
    expect(() => crypto.diffieHellman({
      privateKey: ec.privateKey,
      publicKey: peer.publicKey,
    }), ['node', 'diffieHellman', 'ec', p256]);

    const ecdh1 = crypto.createECDH('prime256v1');
    const ecdh2 = crypto.createECDH('prime256v1');
    expect(() => ecdh1.generateKeys(),
           ['node', 'generateKeys', 'ec', p256]);
    ecdh2.generateKeys();
    expect(() => ecdh1.computeSecret(ecdh2.getPublicKey()),
           ['node', 'computeSecret', 'ec', p256]);

    const dh1 = crypto.getDiffieHellman('modp14');
    const dh2 = crypto.getDiffieHellman('modp14');
    expect(() => dh1.generateKeys(), ['node', 'generateKeys', 'dh']);
    dh2.generateKeys();
    expect(() => dh1.computeSecret(dh2.getPublicKey()),
           ['node', 'computeSecret', 'dh']);

    // BoringSSL does not generate RSA-PSS or DSA keys.
    if (!isBoringSSL) {
      const pss = expect(
        () => crypto.generateKeyPairSync('rsa-pss', {
          modulusLength: 2048,
          hashAlgorithm: 'sha256',
          mgf1HashAlgorithm: 'sha256',
          saltLength: 32,
        }),
        ['node', 'generateKeyPair', 'rsa-pss', {
          ...rsaDetails,
          hashAlgorithm: 'sha256',
          mgf1HashAlgorithm: 'sha256',
          saltLength: 32,
        }]);
      expect(() => crypto.sign('sha256', data, pss.privateKey),
             ['node', 'sign', 'rsa-pss', pss.privateKey.asymmetricKeyDetails]);

      // Key generation reports parameters that OpenSSL chose, such as the
      // divisorLength of a DSA key.
      messages.length = 0;
      const dsa = crypto.generateKeyPairSync('dsa', { modulusLength: 2048 });
      const details = dsa.publicKey.asymmetricKeyDetails;
      assert.strictEqual(typeof details.divisorLength, 'number');
      assert.deepStrictEqual(
        messages.splice(0),
        toMessages([['node', 'generateKeyPair', 'dsa', details]], undefined));
    }

    // Key generation reports the details for every public key encoding.
    for (const publicKeyEncoding of [
      { type: 'spki', format: 'pem' },
      { type: 'spki', format: 'der' },
      { type: 'pkcs1', format: 'pem' },
      { type: 'pkcs1', format: 'der' },
      { format: 'jwk' },
    ]) {
      expect(
        () => crypto.generateKeyPairSync('rsa', {
          modulusLength: 2048,
          publicKeyEncoding,
        }),
        ['node', 'generateKeyPair', 'rsa', rsaDetails]);
    }
    expect(
      () => crypto.generateKeyPairSync('ec', {
        namedCurve: 'P-256',
        publicKeyEncoding: { format: 'jwk' },
        privateKeyEncoding: { format: 'jwk' },
      }),
      ['node', 'generateKeyPair', 'ec', p256]);

    // Subscribers receive a copy of the key details.
    messages.length = 0;
    crypto.sign('sha256', data, ec.privateKey);
    messages[0].details.namedCurve = 'changed';
    assert.deepStrictEqual(ec.privateKey.asymmetricKeyDetails, p256);
    messages.length = 0;
    crypto.sign('sha256', data, ec.privateKey);
    assert.deepStrictEqual(messages[0].details, p256);

    // Keys that are not passed as a KeyObject are loaded once, by the
    // operation, also while the channel has subscribers. A JWK whose kty is
    // read through a getter counts how often the key is loaded.
    {
      async function countLoads(key, fn) {
        const jwk = key.export({ format: 'jwk' });
        const { kty } = jwk;
        let loads = 0;
        Object.defineProperty(jwk, 'kty', {
          enumerable: true,
          get() {
            loads++;
            return kty;
          },
        });
        await fn({ key: jwk, format: 'jwk' });
        return loads;
      }

      const rsaRaw = crypto.privateEncrypt(rsa.privateKey, data);
      const rsaEncrypted = crypto.publicEncrypt(rsa.publicKey, data);
      const ecSignature = crypto.sign('sha256', data, ec.privateKey);
      const cases = [
        [ec.privateKey, 'sign', (key) => crypto.sign('sha256', data, key)],
        [ec.privateKey, 'sign',
         (key) => callback((cb) => crypto.sign('sha256', data, key, cb))],
        [ec.privateKey, 'sign',
         (key) => crypto.createSign('sha256').update(data).sign(key)],
        [ec.publicKey, 'verify',
         (key) => crypto.verify('sha256', data, key, ecSignature)],
        [ec.publicKey, 'verify',
         (key) => callback((cb) => crypto.verify('sha256', data, key,
                                                 ecSignature, cb))],
        [ec.publicKey, 'verify',
         (key) => crypto.createVerify('sha256').update(data)
           .verify(key, ecSignature)],
        [rsa.publicKey, 'publicEncrypt',
         (key) => crypto.publicEncrypt(key, data)],
        [rsa.privateKey, 'privateDecrypt',
         (key) => crypto.privateDecrypt(key, rsaEncrypted)],
        [rsa.privateKey, 'privateEncrypt',
         (key) => crypto.privateEncrypt(key, data)],
        [rsa.publicKey, 'publicDecrypt',
         (key) => crypto.publicDecrypt(key, rsaRaw)],
        [ec.privateKey, 'diffieHellman',
         (key) => crypto.diffieHellman({
           privateKey: key,
           publicKey: peer.publicKey,
         })],
        [ec.privateKey, 'diffieHellman',
         (key) => callback((cb) => crypto.diffieHellman({
           privateKey: key,
           publicKey: peer.publicKey,
         }, cb))],
      ];
      for (const [key, operation, fn] of cases) {
        dc.unsubscribe('crypto.asymmetric.operation', onMessage);
        const unobserved = await countLoads(key, fn);
        assert(unobserved > 0, operation);
        dc.subscribe('crypto.asymmetric.operation', onMessage);
        messages.length = 0;
        const observed = await countLoads(key, fn);
        assert.strictEqual(observed, unobserved, operation);
        assert.deepStrictEqual(
          messages.splice(0).map(({ operation, algorithm, details }) =>
            ({ operation, algorithm, details })),
          [{
            operation,
            algorithm: key.asymmetricKeyType,
            details: key.asymmetricKeyDetails,
          }]);
      }
    }

    // Asynchronous operations publish when they succeed, before the callback
    // runs, with the stack of the call.
    const asyncSignature = await expectAsync(
      () => callback((cb) => crypto.sign('sha256', data, ecPem, cb)),
      ['node', 'sign', 'ec', p256]);
    await expectAsync(
      () => callback((cb) => crypto.verify('sha256', data, ec.publicKey,
                                           asyncSignature, cb)),
      ['node', 'verify', 'ec', p256]);
    await expectAsync(
      () => callback((cb) => crypto.diffieHellman({
        privateKey: ec.privateKey,
        publicKey: peer.publicKey,
      }, cb)),
      ['node', 'diffieHellman', 'ec', p256]);
    await expectAsync(
      () => callback((cb) => crypto.generateKeyPair('ed25519', cb)),
      ['node', 'generateKeyPair', 'ed25519']);
    await expectAsync(
      () => callback((cb) => crypto.generateKeyPair('rsa', {
        modulusLength: 2048,
        publicKeyEncoding: { type: 'spki', format: 'der' },
      }, cb)),
      ['node', 'generateKeyPair', 'rsa', rsaDetails]);
    await expectAsync(() => new Promise((resolve) => {
      crypto.sign(null, data, ed.privateKey, common.mustSucceed(() => {
        // The message is published before the callback runs.
        assert.strictEqual(messages.length, 1);
        resolve();
      }));
    }), ['node', 'sign', 'ed25519']);

    // Asynchronous operations that are called while the channel has no
    // subscribers are not published.
    {
      messages.length = 0;
      dc.unsubscribe('crypto.asymmetric.operation', onMessage);
      const promise = Promise.all([
        callback((cb) => crypto.sign(null, data, ed.privateKey, cb)),
        callback((cb) => crypto.generateKeyPair('ed25519', cb)),
        subtle.sign({ name: 'Ed25519' }, ed.privateKey.toCryptoKey(
          'Ed25519', false, ['sign']), data),
        subtle.generateKey({ name: 'Ed25519' }, false, ['sign', 'verify']),
      ]);
      dc.subscribe('crypto.asymmetric.operation', onMessage);
      await promise;
      assert.strictEqual(messages.length, 0);
    }

    // Operations with secret keys are not published.
    expect(() => {
      crypto.createHmac('sha256', Buffer.alloc(32)).update(data).digest();
      const cipher = crypto.createCipheriv('aes-128-gcm', Buffer.alloc(16),
                                           Buffer.alloc(12));
      cipher.update(data);
      cipher.final();
      crypto.hash('sha256', data);
    });

    // Rejected keys and failed operations publish nothing.
    // The error codes depend on the OpenSSL or BoringSSL version.
    messages.length = 0;
    assert.throws(() => crypto.sign('sha256', data, 'not a key'), Error);
    assert.throws(
      () => crypto.privateDecrypt(rsa.privateKey, Buffer.alloc(256)), Error);
    assert.strictEqual(messages.length, 0);
  }

  if (hasOpenSSL(3, 5)) {
    const { publicKey, privateKey } = expect(
      () => crypto.generateKeyPairSync('ml-kem-768'),
      ['node', 'generateKeyPair', 'ml-kem-768']);
    const { ciphertext } = expect(() => crypto.encapsulate(publicKey),
                                  ['node', 'encapsulate', 'ml-kem-768']);
    expect(() => crypto.decapsulate(privateKey, ciphertext),
           ['node', 'decapsulate', 'ml-kem-768']);
    await expectAsync(
      () => callback((cb) => crypto.encapsulate(publicKey, cb)),
      ['node', 'encapsulate', 'ml-kem-768']);
    await expectAsync(
      () => callback((cb) => crypto.decapsulate(privateKey, ciphertext, cb)),
      ['node', 'decapsulate', 'ml-kem-768']);

    const mlDsa = crypto.generateKeyPairSync('ml-dsa-65');
    expect(() => crypto.sign(null, data, mlDsa.privateKey),
           ['node', 'sign', 'ml-dsa-65']);
  }

  // Web Crypto operations publish when the returned promise is fulfilled.
  {
    const p384 = { name: 'ECDSA', namedCurve: 'P-384' };
    const oaepAlgorithm = {
      name: 'RSA-OAEP',
      modulusLength: 2048,
      publicExponent: new Uint8Array([1, 0, 1]),
      hash: { name: 'SHA-256' },
    };
    const ecdsa = await expectAsync(
      () => subtle.generateKey({ name: 'ECDSA', namedCurve: 'P-384' }, false,
                               ['sign', 'verify']),
      ['webcrypto', 'generateKey', 'ECDSA', p384]);
    const ecdsaParams = { name: 'ECDSA', hash: 'SHA-384' };
    const signature = await expectAsync(
      () => subtle.sign(ecdsaParams, ecdsa.privateKey, data),
      ['webcrypto', 'sign', 'ECDSA', p384]);
    assert(await expectAsync(
      () => subtle.verify(ecdsaParams, ecdsa.publicKey, signature, data),
      ['webcrypto', 'verify', 'ECDSA', p384]));

    // Key generation reports the algorithm of the generated keys.
    const oaep = await expectAsync(
      () => subtle.generateKey({
        name: 'RSA-OAEP',
        modulusLength: 2048,
        publicExponent: new Uint8Array([1, 0, 1]),
        hash: 'SHA-256',
      }, false, ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey']),
      ['webcrypto', 'generateKey', 'RSA-OAEP', oaepAlgorithm]);
    assert.deepStrictEqual(oaep.publicKey.algorithm, oaepAlgorithm);
    const encrypted = await expectAsync(
      () => subtle.encrypt({ name: 'RSA-OAEP' }, oaep.publicKey, data),
      ['webcrypto', 'encrypt', 'RSA-OAEP', oaepAlgorithm]);
    await expectAsync(
      () => subtle.decrypt({ name: 'RSA-OAEP' }, oaep.privateKey, encrypted),
      ['webcrypto', 'decrypt', 'RSA-OAEP', oaepAlgorithm]);

    // A failed operation publishes nothing.
    messages.length = 0;
    await assert.rejects(
      subtle.decrypt({ name: 'RSA-OAEP' }, oaep.privateKey,
                     new Uint8Array(256)),
      { name: 'OperationError' });
    await assert.rejects(
      subtle.sign(ecdsaParams, oaep.privateKey, data),
      { name: 'InvalidAccessError' });
    assert.strictEqual(messages.length, 0);

    // Subscribers receive a copy of the key algorithm.
    messages.length = 0;
    await subtle.encrypt({ name: 'RSA-OAEP' }, oaep.publicKey, data);
    messages[0].details.publicExponent[0] = 9;
    messages[0].details.hash.name = 'changed';
    assert.deepStrictEqual(oaep.publicKey.algorithm, oaepAlgorithm);
    await expectAsync(
      () => subtle.encrypt({ name: 'RSA-OAEP' }, oaep.publicKey, data),
      ['webcrypto', 'encrypt', 'RSA-OAEP', oaepAlgorithm]);

    const aes = await expectAsync(
      () => subtle.generateKey({ name: 'AES-GCM', length: 128 }, true,
                               ['encrypt', 'decrypt']));
    const wrapped = await expectAsync(
      () => subtle.wrapKey('raw', aes, oaep.publicKey, { name: 'RSA-OAEP' }),
      ['webcrypto', 'wrapKey', 'RSA-OAEP', oaepAlgorithm]);
    await expectAsync(
      () => subtle.unwrapKey('raw', wrapped, oaep.privateKey,
                             { name: 'RSA-OAEP' }, 'AES-GCM', false,
                             ['encrypt']),
      ['webcrypto', 'unwrapKey', 'RSA-OAEP', oaepAlgorithm]);

    const ecdhAlgorithm = { name: 'ECDH', namedCurve: 'P-256' };
    const ecdh1 = await subtle.generateKey(ecdhAlgorithm, false,
                                           ['deriveBits', 'deriveKey']);
    const ecdh2 = await subtle.generateKey(ecdhAlgorithm, false,
                                           ['deriveBits', 'deriveKey']);
    const ecdh = { name: 'ECDH', public: ecdh2.publicKey };
    await expectAsync(() => subtle.deriveBits(ecdh, ecdh1.privateKey, 256),
                      ['webcrypto', 'deriveBits', 'ECDH', ecdhAlgorithm]);
    await expectAsync(
      () => subtle.deriveKey(ecdh, ecdh1.privateKey,
                             { name: 'AES-GCM', length: 128 }, false,
                             ['encrypt']),
      ['webcrypto', 'deriveKey', 'ECDH', ecdhAlgorithm]);

    // Operations with secret keys are not published.
    await expectAsync(
      () => subtle.encrypt({ name: 'AES-GCM', iv: new Uint8Array(12) }, aes,
                           data));
    const hmac = await expectAsync(
      () => subtle.generateKey({ name: 'HMAC', hash: 'SHA-256' }, false,
                               ['sign']));
    await expectAsync(() => subtle.sign('HMAC', hmac, data));
    const hkdf = await subtle.importKey('raw', data, 'HKDF', false,
                                        ['deriveBits']);
    await expectAsync(() => subtle.deriveBits({
      name: 'HKDF', hash: 'SHA-256', salt: data, info: data,
    }, hkdf, 128));

    if (hasOpenSSL(3, 5)) {
      for (const name of ['ML-KEM-768', 'MLKEM768-P256']) {
        // Hybrid KEMs are unavailable in FIPS mode.
        if (!SubtleCrypto.supports('generateKey', name)) continue;
        const kem = await expectAsync(
          () => subtle.generateKey({ name }, false,
                                   ['encapsulateBits', 'decapsulateBits',
                                    'encapsulateKey', 'decapsulateKey']),
          ['webcrypto', 'generateKey', name, { name }]);
        const { ciphertext } = await expectAsync(
          () => subtle.encapsulateBits({ name }, kem.publicKey),
          ['webcrypto', 'encapsulateBits', name, { name }]);
        await expectAsync(
          () => subtle.decapsulateBits({ name }, kem.privateKey, ciphertext),
          ['webcrypto', 'decapsulateBits', name, { name }]);
        await expectAsync(
          () => subtle.encapsulateKey({ name }, kem.publicKey, 'HKDF', false,
                                      ['deriveBits']),
          ['webcrypto', 'encapsulateKey', name, { name }]);
        await expectAsync(
          () => subtle.decapsulateKey({ name }, kem.privateKey, ciphertext,
                                      'HKDF', false, ['deriveBits']),
          ['webcrypto', 'decapsulateKey', name, { name }]);
      }

      const mlDsa = await expectAsync(
        () => subtle.generateKey({ name: 'ML-DSA-65' }, false, ['sign']),
        ['webcrypto', 'generateKey', 'ML-DSA-65', { name: 'ML-DSA-65' }]);
      await expectAsync(
        () => subtle.sign({ name: 'ML-DSA-65' }, mlDsa.privateKey, data),
        ['webcrypto', 'sign', 'ML-DSA-65', { name: 'ML-DSA-65' }]);
    }
  }
})().then(common.mustCall());

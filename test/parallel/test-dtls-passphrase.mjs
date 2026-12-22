// Flags: --experimental-dtls --no-warnings

// Test: passphrase support for encrypted private keys.
//
// An encrypted key could not be used at all before: there was nowhere to put
// the passphrase, and the failure reported PEM_read_bio_PrivateKey rather than
// anything about decryption. The option matches node:tls -- same name, string
// only, ignored when the key is not encrypted.

import { hasCrypto, mustNotCall, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { connect, listen } = await import('node:dtls');

const PASSPHRASE = 'password';

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// The encrypted key and certificate test-tls-passphrase uses. A fixed key,
// rather than one generated for each run, matters to the failure cases
// below: decrypting with the wrong passphrase gives random bytes, and about
// one key in 256 has those pass the padding check and fail later, with a
// different error.
const encryptedKey = fixtures.readKey('rsa_private_encrypted.pem', 'utf8');
const encryptedCert = fixtures.readKey('rsa_cert.crt', 'utf8');

assert.match(encryptedKey, /^-----BEGIN ENCRYPTED PRIVATE KEY-----/);

// The correct passphrase decrypts the key, and the endpoint serves with it.
for (const versions of [V12, V13]) {
  const echoed = Promise.withResolvers();

  const endpoint = listen((session) => {
    session.onmessage = (data) => session.send(data);
  }, {
    cert: encryptedCert,
    key: encryptedKey,
    passphrase: PASSPHRASE,
    host: '127.0.0.1',
    port: 0,
    ...versions,
  });

  // Self-signed and not in any CA store, so verification is off here; the
  // point of the test is that the encrypted key loaded and can sign.
  const client = connect('127.0.0.1', endpoint.address.port, {
    rejectUnauthorized: false,
    ...versions,
  });

  await client.opened;
  client.onmessage = (data) => echoed.resolve(data.toString());
  client.send('hello');

  assert.strictEqual(await echoed.promise, 'hello');

  await client.close();
  await endpoint.close();
}

// The wrong passphrase and no passphrase both fail, and say why. The code
// comes from OpenSSL and could shift if the bundled version changes.
for (const passphrase of [`${PASSPHRASE}-wrong`, undefined]) {
  assert.throws(() => listen(mustNotCall(), {
    cert: encryptedCert,
    key: encryptedKey,
    passphrase,
    host: '127.0.0.1',
    port: 0,
  }), { code: 'ERR_OSSL_BAD_DECRYPT' });
}

// A passphrase supplied for a key that is not encrypted is ignored.
{
  const cert = fixtures.readKey('agent1-cert.pem').toString();
  const key = fixtures.readKey('agent1-key.pem').toString();

  for (const passphrase of ['not needed', undefined, null]) {
    const endpoint = listen(mustNotCall(), {
      cert, key, passphrase, host: '127.0.0.1', port: 0,
    });
    await endpoint.close();
  }
}

// The passphrase is a string, matching node:tls, even though key and cert
// also accept a Buffer.
for (const passphrase of [123, Buffer.from(PASSPHRASE), {}, []]) {
  assert.throws(() => listen(mustNotCall(), {
    cert: encryptedCert,
    key: encryptedKey,
    passphrase,
    host: '127.0.0.1',
    port: 0,
  }), { code: 'ERR_INVALID_ARG_TYPE' });
}

// connect() takes it too, for client certificates.
{
  const endpoint = listen(mustNotCall(), {
    cert: fixtures.readKey('agent1-cert.pem').toString(),
    key: fixtures.readKey('agent1-key.pem').toString(),
    host: '127.0.0.1',
    port: 0,
  });

  assert.throws(() => connect('127.0.0.1', endpoint.address.port, {
    cert: encryptedCert,
    key: encryptedKey,
    passphrase: `${PASSPHRASE}-wrong`,
    rejectUnauthorized: false,
  }), { code: 'ERR_OSSL_BAD_DECRYPT' });

  await endpoint.close();
}

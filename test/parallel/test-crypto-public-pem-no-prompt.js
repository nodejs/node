'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('node:assert');
const { createPublicKey, createVerify, publicEncrypt, verify } = require('node:crypto');
const { spawnSyncAndAssert } = require('../common/child_process');
const fixtures = require('../common/fixtures');

if (process.argv[2] !== 'child') {
  // OpenSSL can open the terminal directly to prompt for a passphrase.
  spawnSyncAndAssert(process.execPath, [__filename, 'child'], {
    detached: true,
    stdio: ['ignore', 'pipe', 'pipe'],
    timeout: common.platformTimeout(10_000),
  }, { stderr: '' });
  return;
}

const body = fixtures.readKey('rsa_public_2048.pem', 'ascii')
  .trimEnd().split(/\r?\n/).slice(1, -1).join('\n');
const data = Buffer.from('data');
const signature = Buffer.alloc(256);

for (const label of ['PUBLIC KEY', 'RSA PUBLIC KEY', 'CERTIFICATE']) {
  const pem = `-----BEGIN ${label}-----\n` +
              'Proc-Type: 4,ENCRYPTED\n' +
              'DEK-Info: AES-128-CBC,00000000000000000000000000000000\n\n' +
              `${body}\n-----END ${label}-----\n`;

  assert.throws(() => createPublicKey(pem), Error);
  assert.throws(() => verify('sha256', data, pem, signature), Error);
  assert.throws(() => {
    createVerify('sha256').update(data).verify(pem, signature);
  }, Error);
  assert.throws(() => publicEncrypt(pem, data), Error);
}

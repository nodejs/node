'use strict';
// This test checks the usage of --use-bundled-ca and --use-openssl-ca arguments
// to verify that both are not used at the same time.
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const os = require('os');
const childProcess = require('child_process');
const result = childProcess.spawnSync(
  process.execPath,
  [ '--use-bundled-ca', '--use-openssl-ca', '-p', 'process.version' ],
  { encoding: 'utf8' }
);

assert.strictEqual(result.stderr, `${process.execPath
}: either --use-openssl-ca or --use-bundled-ca can be used, not both${os.EOL}`
);
assert.strictEqual(result.status, 9);

const useSystemCA = childProcess.spawnSync(
  process.execPath,
  [ '--use-openssl-ca', '--use-system-ca', '-p', 'process.version' ],
  { encoding: 'utf8' }
);

assert.strictEqual(useSystemCA.stderr, `${process.execPath
}: either --use-openssl-ca or --use-system-ca can be used, not both${os.EOL}`
);
assert.strictEqual(useSystemCA.status, 9);

// NODE_USE_SYSTEM_CA=1 does not hide the conflict between the two flags.
const bothFlagsWithEnv = childProcess.spawnSync(
  process.execPath,
  [ '--use-openssl-ca', '--use-system-ca', '-p', 'process.version' ],
  { env: { ...process.env, NODE_USE_SYSTEM_CA: '1' } }
);
assert.strictEqual(bothFlagsWithEnv.status, 9);

// --use-openssl-ca takes precedence over NODE_USE_SYSTEM_CA=1.
const openSSLCAWithEnv = childProcess.spawnSync(
  process.execPath,
  [ '--use-openssl-ca', '--expose-internals', '-p',
    'require("internal/options").getOptionValue("--use-system-ca")' ],
  { encoding: 'utf8', env: { ...process.env, NODE_USE_SYSTEM_CA: '1' } }
);
assert.strictEqual(openSSLCAWithEnv.stderr, '');
assert.strictEqual(openSSLCAWithEnv.stdout.trim(), 'false');
assert.strictEqual(openSSLCAWithEnv.status, 0);

const useBundledCA = childProcess.spawnSync(process.execPath, [
  '--use-bundled-ca',
  '-p', 'process.version']);
assert.strictEqual(useBundledCA.status, 0);

const useOpenSSLCA = childProcess.spawnSync(process.execPath, [
  '--use-openssl-ca',
  '-p', 'process.version']);
assert.strictEqual(useOpenSSLCA.status, 0);

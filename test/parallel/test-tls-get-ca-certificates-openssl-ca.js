'use strict';
// Flags: --expose-internals
// This tests that tls.getCACertificates('default') returns the certificates
// that OpenSSL may load from its default locations when --use-openssl-ca is
// used, checking them against what TLS connections actually trust.

const common = require('../common');
if (!common.hasCrypto) common.skip('missing crypto');

const assert = require('assert');
const fixtures = require('../common/fixtures');

if (process.argv[2] === 'child') {
  const tls = require('tls');
  const { once } = require('events');

  // Connects to a server using the given fixture certificate, with the
  // default CA certificates, and returns the verification error code, if any.
  async function connect(name) {
    const server = tls.createServer({
      key: fixtures.readKey(`${name}-key.pem`),
      cert: fixtures.readKey(`${name}-cert.pem`),
    }, (socket) => socket.end());
    server.listen(0);
    await once(server, 'listening');
    const socket = tls.connect({
      port: server.address().port,
      checkServerIdentity: () => undefined,
    });
    try {
      await once(socket, 'secureConnect');
      return null;
    } catch (err) {
      return err.code;
    } finally {
      socket.destroy();
      server.close();
    }
  }

  (async () => {
    const result = { certs: tls.getCACertificates('default') };
    if (process.env.CHECK_CONNECTIONS) {
      result.agent1 = await connect('agent1');  // Issued by ca1.
      result.agent3 = await connect('agent3');  // Issued by ca2.
      result.agent8 = await connect('agent8');  // Issued by fake-startcom-root.
    }
    console.log(JSON.stringify(result));
  })().then(common.mustCall());
  return;
}

const fs = require('fs');
const path = require('path');
const tmpdir = require('../common/tmpdir');
const { spawnSyncAndAssert } = require('../common/child_process');
const {
  assertEqualCerts,
  getSystemCertPathCerts,
  includesCert,
  untrustedLeafErrorCode,
} = require('../common/tls');
const { X509Certificate } = require('crypto');
const { execFileSync } = require('child_process');
const { isBoringSSL, opensslCli } = require('../common/crypto');

tmpdir.refresh();

// OpenSSL looks up certificates in SSL_CERT_DIR lazily, by the hash of the
// issuer's subject name, so it only ever reads files named after that hash
// (`openssl x509 -subject_hash -noout -in <cert>`).
const certDir = tmpdir.resolve('certs');
fs.mkdirSync(certDir);
fs.copyFileSync(fixtures.path('keys', 'ca2-cert.pem'),
                tmpdir.resolve('certs', 'd5150732.0'));
// Also in SSL_CERT_FILE; it's trusted, and reported, only once.
fs.copyFileSync(fixtures.path('keys', 'ca1-cert.pem'),
                tmpdir.resolve('certs', '468820ba.0'));
// Not a hashed name, so OpenSSL never reads it: neither trusted nor reported.
fs.copyFileSync(fixtures.path('keys', 'fake-startcom-root-cert.pem'),
                tmpdir.resolve('certs', 'ca-bundle.crt'));
// SSL_CERT_DIR can be a list; directories that don't exist are skipped
// silently.
const certDirs = [tmpdir.resolve('does-not-exist'), certDir]
  .join(path.delimiter);
const emptyDir = tmpdir.resolve('empty');
fs.mkdirSync(emptyDir);

// In BoringSSL builds, only the certificates in SSL_CERT_FILE are reported, so
// the tests don't put any in SSL_CERT_DIR there.
const certDirEnv = isBoringSSL ? emptyDir : certDirs;

const env = { ...process.env };
delete env.NODE_OPTIONS;
delete env.NODE_USE_SYSTEM_CA;
delete env.NODE_EXTRA_CA_CERTS;

function run(extraEnv, flags = ['--use-openssl-ca']) {
  const { child } = spawnSyncAndAssert(
    process.execPath,
    [...flags, __filename, 'child'],
    { env: { ...env, ...extraEnv } },
    { stderr: '' },
  );
  return JSON.parse(child.stdout);
}

const ca1 = fixtures.readKey('ca1-cert.pem', 'utf8');
const ca2 = fixtures.readKey('ca2-cert.pem', 'utf8');
const startcom = fixtures.readKey('fake-startcom-root-cert.pem', 'utf8');
const dirCerts = isBoringSSL ? [] : [ca2];
const agent3Error = isBoringSSL ? untrustedLeafErrorCode : null;

// Builds configured with --openssl-system-ca-path always trust that file, in
// every mode.
const systemCAPath = process.config.variables.openssl_system_ca_path;
const systemCACerts = getSystemCertPathCerts();

// Asserts that `certs` are exactly `expected`, plus the certificates from
// --openssl-system-ca-path, without duplicates.
function assertExactCerts(certs, expected) {
  const all = new Map([...expected, ...systemCACerts].map(
    (pem) => [new X509Certificate(pem).fingerprint256, pem]));
  assertEqualCerts(certs, [...all.values()]);
  assert.strictEqual(certs.length, all.size);
}

// The certificates from SSL_CERT_FILE and SSL_CERT_DIR are reported, and are
// the only ones trusted.
{
  const result = run({
    SSL_CERT_FILE: fixtures.path('keys', 'ca1-cert.pem'),
    SSL_CERT_DIR: certDirEnv,
    CHECK_CONNECTIONS: '1',
  });
  assertExactCerts(result.certs, [ca1, ...dirCerts]);
  assert.strictEqual(result.agent1, null);
  assert.strictEqual(result.agent3, agent3Error);
  assert.strictEqual(result.agent8, untrustedLeafErrorCode);
}

// NODE_EXTRA_CA_CERTS is added on top of the OpenSSL store.
{
  const result = run({
    SSL_CERT_FILE: fixtures.path('keys', 'ca1-cert.pem'),
    SSL_CERT_DIR: certDirEnv,
    NODE_EXTRA_CA_CERTS: fixtures.path('keys', 'fake-startcom-root-cert.pem'),
    CHECK_CONNECTIONS: '1',
  });
  assertExactCerts(result.certs, [ca1, ...dirCerts, startcom]);
  assert.strictEqual(result.agent1, null);
  assert.strictEqual(result.agent3, agent3Error);
  assert.strictEqual(result.agent8, null);
}

// Builds configured with --openssl-use-def-ca-store use the OpenSSL store by
// default, without --use-openssl-ca.
if (process.config.target_defaults.defines.includes('NODE_OPENSSL_CERT_STORE')) {
  const result = run({
    SSL_CERT_FILE: fixtures.path('keys', 'ca1-cert.pem'),
    SSL_CERT_DIR: certDirEnv,
    CHECK_CONNECTIONS: '1',
  }, []);
  assertExactCerts(result.certs, [ca1, ...dirCerts]);
  assert.strictEqual(result.agent1, null);
  assert.strictEqual(result.agent3, agent3Error);
  assert.strictEqual(result.agent8, untrustedLeafErrorCode);
}

// For these directories, a certificate is reported exactly when TLS trusts it.
// The names are ones that OpenSSL's lookup may or may not read (depending on
// e.g. the hash, sequence gaps, and the file system's case sensitivity); the
// test doesn't encode those rules, it only checks that getCACertificates()
// agrees with OpenSSL. (In general the result is what OpenSSL may load: a
// certificate in a file named after another certificate's hash is reported,
// but only trusted once that other name has been looked up.)
for (const files of isBoringSSL ? [] : [
  { 'd5150732.1': 'ca2-cert.pem', '00000000.0': 'ca1-cert.pem' },
  { 'D5150732.0': 'ca2-cert.pem', '468820BA.0': 'ca1-cert.pem' },
  { 'd5150732.00': 'ca2-cert.pem', '468820ba.01': 'ca1-cert.pem' },
]) {
  const dir = tmpdir.resolve(`dir-${Object.keys(files).join('-')}`);
  fs.mkdirSync(dir);
  for (const [name, fixture] of Object.entries(files)) {
    fs.copyFileSync(fixtures.path('keys', fixture), path.join(dir, name));
  }
  const result = run({
    SSL_CERT_FILE: tmpdir.resolve('does-not-exist.pem'),
    SSL_CERT_DIR: dir,
    CHECK_CONNECTIONS: '1',
  });
  assert.strictEqual(includesCert(result.certs, ca1), result.agent1 === null,
                     `ca1 in ${dir}: ${JSON.stringify(result.agent1)}`);
  assert.strictEqual(includesCert(result.certs, ca2), result.agent3 === null,
                     `ca2 in ${dir}: ${JSON.stringify(result.agent3)}`);
}

// Certificates in the "TRUSTED CERTIFICATE" form carry OpenSSL trust settings.
// Those that the settings rule out for TLS server authentication are neither
// trusted nor reported.
if (opensslCli) {
  const cases = [
    { args: ['-addreject', 'serverAuth'], trusted: false },
    { args: ['-addtrust', 'emailProtection'], trusted: false },
    { args: ['-addtrust', 'serverAuth'], trusted: true },
  ];
  for (const { args, trusted } of cases) {
    const name = args.join('');
    const file = tmpdir.resolve(`ca1-${name}.pem`);
    execFileSync(opensslCli, ['x509', '-in', fixtures.path('keys', 'ca1-cert.pem'),
                              '-trustout', ...args, '-out', file]);
    const locations = [{ SSL_CERT_FILE: file, SSL_CERT_DIR: emptyDir }];
    if (!isBoringSSL) {
      const dir = tmpdir.resolve(`dir-${name}`);
      fs.mkdirSync(dir);
      fs.copyFileSync(file, path.join(dir, '468820ba.0'));
      locations.push({
        SSL_CERT_FILE: tmpdir.resolve('does-not-exist.pem'),
        SSL_CERT_DIR: dir,
      });
    }
    for (const location of locations) {
      const result = run({ ...location, CHECK_CONNECTIONS: '1' });
      const message = `${name}: ${JSON.stringify(location)}`;
      assert.strictEqual(includesCert(result.certs, ca1), trusted, message);
      assert.strictEqual(result.agent1 === null, trusted,
                         `${message}: ${result.agent1}`);
    }
  }
}

// The --openssl-system-ca-path certificates are also reported when the
// bundled CA store is used.
if (systemCAPath) {
  const { certs } = run({}, ['--use-bundled-ca']);
  for (const cert of systemCACerts) {
    assert(includesCert(certs, cert), `missing ${systemCAPath} cert`);
  }
}

// An empty OpenSSL store yields no certificates (apart from any from
// --openssl-system-ca-path) rather than the bundled ones.
{
  const result = run({
    SSL_CERT_FILE: tmpdir.resolve('does-not-exist.pem'),
    SSL_CERT_DIR: emptyDir,
  });
  assertExactCerts(result.certs, []);
}

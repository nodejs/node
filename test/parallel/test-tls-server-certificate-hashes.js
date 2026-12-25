'use strict';

// Tests W3C WebTransport-style serverCertificateHashes verification across
// TLS (tls.connect and TLSSocket), HTTPS (including Agent pooling/session
// isolation), and HTTP/2 clients.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const { isBoringSSL } = require('../common/crypto');
const fixtures = require('../common/fixtures');

const assert = require('node:assert');
const crypto = require('node:crypto');
const http2 = require('node:http2');
const https = require('node:https');
const net = require('node:net');
const tls = require('node:tls');

function createSelfSignedCert({
  keyType = 'ec',
  namedCurve = 'prime256v1',
  modulusLength = 2048,
  notBeforeOffsetMs = -60 * 1000,
  notAfterOffsetMs = 7 * 24 * 60 * 60 * 1000,
  subject = [{ name: 'CN', value: 'wrong-hostname.invalid' }],
} = {}) {
  let keys;
  if (keyType === 'ec') {
    keys = crypto.generateKeyPairSync('ec', { namedCurve });
  } else if (keyType === 'ed25519') {
    keys = crypto.generateKeyPairSync('ed25519');
  } else if (keyType === 'rsa') {
    keys = crypto.generateKeyPairSync('rsa', { modulusLength });
  } else {
    throw new Error(`Unsupported keyType: ${keyType}`);
  }

  const now = Date.now();
  const cert = crypto.generateX509CertificateSync({
    subject,
    publicKey: keys.publicKey,
    serialNumber: 1n,
    notBefore: new Date(now + notBeforeOffsetMs),
    notAfter: new Date(now + notAfterOffsetMs),
    signature: {
      key: keys.privateKey,
      digest: keyType === 'ed25519' ? null : 'sha256',
    },
  });

  const der = cert.raw;
  return {
    key: keys.privateKey.export({ type: 'pkcs8', format: 'pem' }),
    cert: cert.toString(),
    sha256: crypto.createHash('sha256').update(der).digest(),
    sha384: crypto.createHash('sha384').update(der).digest(),
    sha512: crypto.createHash('sha512').update(der).digest(),
  };
}

function encodeDerLength(n) {
  if (n < 0x80) return Buffer.from([n]);
  const bytes = [];
  while (n > 0) {
    bytes.unshift(n & 0xff);
    n >>= 8;
  }
  return Buffer.from([0x80 | bytes.length, ...bytes]);
}

function encodeDer(tag, content) {
  return Buffer.concat([
    Buffer.from([tag]),
    encodeDerLength(content.length),
    content,
  ]);
}

function encodeDerUtcTime(date) {
  const pad = (n) => String(n).padStart(2, '0');
  const s = pad(date.getUTCFullYear() % 100) +
    pad(date.getUTCMonth() + 1) +
    pad(date.getUTCDate()) +
    pad(date.getUTCHours()) +
    pad(date.getUTCMinutes()) +
    pad(date.getUTCSeconds()) + 'Z';
  return encodeDer(0x17, Buffer.from(s, 'ascii'));
}

// Builds a minimal self-signed ECDSA P-256 certificate in DER so we can test
// X.509v1 certificates and inverted validity windows (notAfter < notBefore),
// which crypto.generateX509CertificateSync() intentionally does not produce.
function createRawEcCert({ version = 3, notBefore, notAfter }) {
  const keys = crypto.generateKeyPairSync('ec', { namedCurve: 'prime256v1' });
  const spki = keys.publicKey.export({ type: 'spki', format: 'der' });
  // ecdsa-with-SHA256 OID (1.2.840.10045.4.3.2)
  const sigAlg = encodeDer(0x30, Buffer.from('06082a8648ce3d040302', 'hex'));
  const serial = encodeDer(0x02, Buffer.from([1]));
  const cn = encodeDer(0x30, Buffer.concat([
    encodeDer(0x06, Buffer.from('550403', 'hex')),
    encodeDer(0x0c, Buffer.from('wrong-hostname.invalid', 'ascii')),
  ]));
  const name = encodeDer(0x30, encodeDer(0x31, cn));
  const validity = encodeDer(0x30, Buffer.concat([
    encodeDerUtcTime(notBefore),
    encodeDerUtcTime(notAfter),
  ]));
  const tbsParts = [];
  if (version === 3) {
    tbsParts.push(encodeDer(0xa0, encodeDer(0x02, Buffer.from([2]))));
  }
  tbsParts.push(serial, sigAlg, name, validity, name, spki);
  const tbs = encodeDer(0x30, Buffer.concat(tbsParts));
  const sig = crypto.sign('sha256', tbs, keys.privateKey);
  const der = encodeDer(0x30, Buffer.concat([
    tbs,
    sigAlg,
    encodeDer(0x03, Buffer.concat([Buffer.from([0]), sig])),
  ]));
  const pem = '-----BEGIN CERTIFICATE-----\n' +
    der.toString('base64').match(/.{1,64}/g).join('\n') +
    '\n-----END CERTIFICATE-----\n';
  return {
    key: keys.privateKey.export({ type: 'pkcs8', format: 'pem' }),
    cert: pem,
    sha256: crypto.createHash('sha256').update(der).digest(),
  };
}

function connectTls(port, options) {
  return new Promise((resolve, reject) => {
    const socket = tls.connect({
      host: '127.0.0.1',
      port,
      ...options,
    });
    socket.once('secureConnect', () => {
      const authorized = socket.authorized;
      socket.end();
      resolve({ authorized });
    });
    socket.once('error', (err) => {
      reject(err);
    });
  });
}

function requestHttps(port, options) {
  return new Promise((resolve, reject) => {
    const req = https.request({
      host: '127.0.0.1',
      port,
      path: '/',
      ...options,
    }, (res) => {
      let body = '';
      res.setEncoding('utf8');
      res.on('data', (chunk) => { body += chunk; });
      res.on('end', () => resolve({ statusCode: res.statusCode, body }));
    });
    req.on('error', reject);
    req.end();
  });
}

function requestHttp2(port, options) {
  return new Promise((resolve, reject) => {
    const client = http2.connect(`https://127.0.0.1:${port}`, options);
    client.on('error', reject);
    const req = client.request({ ':path': '/' });
    req.on('error', (err) => {
      client.destroy();
      reject(err);
    });
    let body = '';
    req.setEncoding('utf8');
    req.on('data', (chunk) => { body += chunk; });
    req.on('end', () => {
      client.close();
      resolve(body);
    });
    req.end();
  });
}

async function withTlsServer(certInfo, fn) {
  const server = tls.createServer({
    key: certInfo.key,
    cert: certInfo.cert,
  }, (socket) => {
    socket.end();
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  try {
    await fn(server.address().port);
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}

async function main() {
  const validEc = createSelfSignedCert({ keyType: 'ec' });
  const validEd25519 = createSelfSignedCert({ keyType: 'ed25519' });
  const tooLongEc = createSelfSignedCert({
    keyType: 'ec',
    notBeforeOffsetMs: -60 * 1000,
    notAfterOffsetMs: 15 * 24 * 60 * 60 * 1000,
  });
  const expiredEc = createSelfSignedCert({
    keyType: 'ec',
    notBeforeOffsetMs: -5 * 24 * 60 * 60 * 1000,
    notAfterOffsetMs: -60 * 1000,
  });
  const notYetValidEc = createSelfSignedCert({
    keyType: 'ec',
    notBeforeOffsetMs: 24 * 60 * 60 * 1000,
    notAfterOffsetMs: 5 * 24 * 60 * 60 * 1000,
  });
  const rsaCert = createSelfSignedCert({ keyType: 'rsa' });
  const now = Date.now();
  const v1Ec = createRawEcCert({
    version: 1,
    notBefore: new Date(now - 60 * 1000),
    notAfter: new Date(now + 24 * 60 * 60 * 1000),
  });
  const invertedValidityEc = createRawEcCert({
    version: 3,
    notBefore: new Date(now + 60 * 60 * 1000),
    notAfter: new Date(now - 60 * 60 * 1000),
  });
  const wrongHash = Buffer.alloc(32, 0xaa);

  // 1. Validation & conflicting option errors
  assert.throws(() => {
    tls.connect({ port: 1, serverCertificateHashes: 'not-an-array' });
  }, { code: 'ERR_INVALID_ARG_TYPE' });

  assert.throws(() => {
    tls.connect({
      port: 1,
      serverCertificateHashes: [{ algorithm: 123, value: validEc.sha256 }],
    });
  }, { code: 'ERR_INVALID_ARG_TYPE' });

  assert.throws(() => {
    tls.connect({
      port: 1,
      serverCertificateHashes: [{ algorithm: 'sha-256', value: 'hex-string' }],
    });
  }, { code: 'ERR_INVALID_ARG_TYPE' });

  assert.throws(() => {
    tls.connect({
      port: 1,
      rejectUnauthorized: false,
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    });
  }, { code: 'ERR_INVALID_ARG_VALUE' });

  assert.throws(() => {
    tls.connect({
      port: 1,
      session: Buffer.from('fake-session'),
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    });
  }, { code: 'ERR_INVALID_ARG_VALUE' });

  assert.throws(() => {
    tls.connect({
      port: 1,
      checkServerIdentity: () => undefined,
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    });
  }, { code: 'ERR_INVALID_ARG_VALUE' });

  // Direct TLSSocket constructor validation & conflict checks
  assert.throws(() => {
    new tls.TLSSocket(null, {
      isServer: true,
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    });
  }, { code: 'ERR_INVALID_ARG_VALUE' });

  assert.throws(() => {
    new tls.TLSSocket(null, {
      isServer: false,
      rejectUnauthorized: false,
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    });
  }, { code: 'ERR_INVALID_ARG_VALUE' });

  assert.throws(() => {
    new tls.TLSSocket(null, {
      isServer: false,
      session: Buffer.from('fake-session'),
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    });
  }, { code: 'ERR_INVALID_ARG_VALUE' });

  // HTTP/2 conflicting option checks
  assert.throws(() => {
    http2.connect('https://127.0.0.1:1', {
      rejectUnauthorized: false,
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    });
  }, { code: 'ERR_INVALID_ARG_VALUE' });

  assert.throws(() => {
    http2.connect('https://127.0.0.1:1', {
      checkServerIdentity: () => undefined,
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    });
  }, { code: 'ERR_INVALID_ARG_VALUE' });

  // 2. TLS client verification tests with valid ECDSA P-256 cert
  await withTlsServer(validEc, common.mustCall(async (port) => {
    // Matching sha-256 (Uint8Array), bypasses CA and hostname check
    const mutableHash = new Uint8Array(validEc.sha256);
    const p = connectTls(port, {
      servername: 'other-host.example',
      serverCertificateHashes: [{ algorithm: 'sha-256', value: mutableHash }],
    });
    // Mutating the caller buffer after connect() must not affect verification.
    mutableHash.fill(0);
    const res = await p;
    assert.strictEqual(res.authorized, true);

    // Case-insensitive algorithm name ("SHA-256") and ArrayBuffer value
    const ab = validEc.sha256.buffer.slice(
      validEc.sha256.byteOffset,
      validEc.sha256.byteOffset + validEc.sha256.byteLength,
    );
    await connectTls(port, {
      serverCertificateHashes: [{ algorithm: 'SHA-256', value: ab }],
    });

    // DataView with non-zero byteOffset
    const padded = new Uint8Array(4 + validEc.sha256.length + 4);
    padded.set(validEc.sha256, 4);
    const dv = new DataView(padded.buffer, 4, validEc.sha256.length);
    await connectTls(port, {
      serverCertificateHashes: [{ algorithm: 'sha-256', value: dv }],
    });

    // SHA-384 and SHA-512 support
    await connectTls(port, {
      serverCertificateHashes: [{ algorithm: 'sha-384', value: validEc.sha384 }],
    });
    await connectTls(port, {
      serverCertificateHashes: [{ algorithm: 'sha-512', value: validEc.sha512 }],
    });

    // Multiple hashes: unknown algorithm + wrong hash + matching hash
    await connectTls(port, {
      serverCertificateHashes: [
        { algorithm: 'unknown-algo', value: wrongHash },
        { algorithm: 'sha-256', value: wrongHash },
        { algorithm: 'sha-256', value: validEc.sha256 },
      ],
    });

    // Wrong hash must fail AND must NOT fall back to PKI even if `ca` trusts cert
    await assert.rejects(connectTls(port, {
      ca: validEc.cert,
      servername: 'wrong-hostname.invalid',
      serverCertificateHashes: [{ algorithm: 'sha-256', value: wrongHash }],
    }), Error);

    // Non-empty list with only unknown algorithms must fail (NO PKI fallback)
    await assert.rejects(connectTls(port, {
      ca: validEc.cert,
      servername: 'wrong-hostname.invalid',
      serverCertificateHashes: [{ algorithm: 'md5', value: validEc.sha256 }],
    }), Error);

    // Empty array uses standard Web PKI (fails without CA)
    await assert.rejects(connectTls(port, {
      serverCertificateHashes: [],
    }), Error);

    // Detached ArrayBuffer must not crash and must fail hash matching
    const detachedAb = new ArrayBuffer(32);
    structuredClone(detachedAb, { transfer: [detachedAb] });
    assert.strictEqual(detachedAb.detached, true);
    await assert.rejects(connectTls(port, {
      serverCertificateHashes: [{ algorithm: 'sha-256', value: detachedAb }],
    }), Error);

    // Direct tls.connect({ socket }) wrapping a net.Socket with
    // serverCertificateHashes
    await new Promise((resolve, reject) => {
      const raw = net.connect(port, '127.0.0.1', common.mustCall(() => {
        const sock = tls.connect({
          socket: raw,
          serverCertificateHashes: [
            { algorithm: 'sha-256', value: validEc.sha256 },
          ],
        });
        sock.once('secureConnect', common.mustCall(() => {
          assert.strictEqual(sock.authorized, true);
          sock.end();
          resolve();
        }));
        sock.once('error', reject);
      }));
      raw.once('error', reject);
    });
  }));

  // 3. Ed25519 certificate is allowed (BoringSSL does not support Ed25519
  //    certificates in TLS handshakes).
  if (!isBoringSSL) {
    await withTlsServer(validEd25519, common.mustCall(async (port) => {
      const res = await connectTls(port, {
        serverCertificateHashes: [
          { algorithm: 'sha-256', value: validEd25519.sha256 },
        ],
      });
      assert.strictEqual(res.authorized, true);
    }));
  }

  // 4. Custom certificate requirement rejections
  for (const badCert of [
    tooLongEc,
    expiredEc,
    notYetValidEc,
    rsaCert,
    v1Ec,
    invertedValidityEc,
  ]) {
    await withTlsServer(badCert, common.mustCall(async (port) => {
      await assert.rejects(connectTls(port, {
        serverCertificateHashes: [
          { algorithm: 'sha-256', value: badCert.sha256 },
        ],
      }), Error);
    }));
  }

  // SPKI blocklist takes precedence even when serverCertificateHashes is set.
  {
    const blockedCertPem = fixtures.readKey('blocked-key-leaf-cert.pem');
    const blockedCert = {
      key: fixtures.readKey('blocked-ca-key.pem'),
      cert: blockedCertPem,
      sha256: crypto.createHash('sha256')
        .update(new crypto.X509Certificate(blockedCertPem).raw)
        .digest(),
    };
    await withTlsServer(blockedCert, common.mustCall(async (port) => {
      await assert.rejects(connectTls(port, {
        serverCertificateHashes: [
          { algorithm: 'sha-256', value: blockedCert.sha256 },
        ],
      }), { code: 'CERT_REVOKED' });
    }));
  }

  // 5. HTTPS client + Agent pooling & TLS session cache isolation
  {
    const server = https.createServer({
      key: validEc.key,
      cert: validEc.cert,
    }, (req, res) => {
      res.end('https-ok');
    });
    await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
    const port = server.address().port;
    const agent = new https.Agent({ keepAlive: true });
    try {
      const res = await requestHttps(port, {
        agent,
        serverCertificateHashes: [
          { algorithm: 'sha-256', value: validEc.sha256 },
        ],
      });
      assert.strictEqual(res.statusCode, 200);
      assert.strictEqual(res.body, 'https-ok');

      // Different hash must NOT reuse the pooled socket or cached TLS session
      await assert.rejects(requestHttps(port, {
        agent,
        serverCertificateHashes: [
          { algorithm: 'sha-256', value: wrongHash },
        ],
      }), Error);

      // Standard PKI request must NOT reuse the hash-verified socket/session
      await assert.rejects(requestHttps(port, { agent }), Error);

      // Agent key collision regression: unknown algorithm with ':' / ',' must
      // NOT collide with a multi-entry policy containing a valid sha-256 hash.
      const multiRes = await requestHttps(port, {
        agent,
        serverCertificateHashes: [
          { algorithm: 'foo', value: new Uint8Array([0]) },
          { algorithm: 'sha-256', value: validEc.sha256 },
        ],
      });
      assert.strictEqual(multiRes.statusCode, 200);

      await assert.rejects(requestHttps(port, {
        agent,
        serverCertificateHashes: [
          { algorithm: 'foo:00,sha-256', value: validEc.sha256 },
        ],
      }), Error);
    } finally {
      agent.destroy();
      await new Promise((resolve) => server.close(resolve));
    }
  }

  // 6. HTTP/2 client
  {
    const server = http2.createSecureServer({
      key: validEc.key,
      cert: validEc.cert,
    });
    server.on('stream', (stream) => {
      stream.respond({ ':status': 200 });
      stream.end('h2-ok');
    });
    await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
    const port = server.address().port;
    try {
      const body = await requestHttp2(port, {
        serverCertificateHashes: [
          { algorithm: 'sha-256', value: validEc.sha256 },
        ],
      });
      assert.strictEqual(body, 'h2-ok');

      await assert.rejects(requestHttp2(port, {
        serverCertificateHashes: [
          { algorithm: 'sha-256', value: wrongHash },
        ],
      }), Error);
    } finally {
      await new Promise((resolve) => server.close(resolve));
    }
  }
}

main().then(common.mustCall());

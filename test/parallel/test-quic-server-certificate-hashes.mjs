// Flags: --experimental-quic --no-warnings

// Tests W3C WebTransport-style serverCertificateHashes verification for QUIC
// client connections across 'auto' and 'strict' verifyPeer modes.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import { isBoringSSL } from '../common/crypto.js';
import assert from 'node:assert';
import crypto from 'node:crypto';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('node:quic');

function createSelfSignedCert({
  keyType = 'ec',
  namedCurve = 'prime256v1',
  modulusLength = 2048,
  notBeforeOffsetMs = -60 * 1000,
  notAfterOffsetMs = 7 * 24 * 60 * 60 * 1000,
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
    subject: [{ name: 'CN', value: 'wrong-hostname.invalid' }],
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
    key: keys.privateKey,
    cert: Buffer.from(cert.toString()),
    sha256: crypto.createHash('sha256').update(der).digest(),
    sha384: crypto.createHash('sha384').update(der).digest(),
    sha512: crypto.createHash('sha512').update(der).digest(),
  };
}

async function withQuicServer(certInfo, fn) {
  const serverEndpoint = await listen((serverSession) => {
    serverSession.opened.then(() => {
      serverSession.close();
    }).catch(() => {});
  }, {
    sni: { '*': { keys: [certInfo.key], certs: [certInfo.cert] } },
    alpn: ['quic-test'],
  });

  try {
    await fn(serverEndpoint.address);
  } finally {
    await serverEndpoint.close();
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
  const wrongHash = Buffer.alloc(32, 0xbb);

  await withQuicServer(validEc, mustCall(async (address) => {
    // 1. Conflicting options rejected
    await assert.rejects(listen(() => {}, {
      sni: { '*': { keys: [validEc.key], certs: [validEc.cert] } },
      alpn: ['quic-test'],
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    }), { code: 'ERR_INVALID_ARG_VALUE' });

    await assert.rejects(connect(address, {
      alpn: 'quic-test',
      verifyPeer: 'manual',
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    }), { code: 'ERR_INVALID_ARG_VALUE' });

    await assert.rejects(connect(address, {
      alpn: 'quic-test',
      sessionTicket: {
        ticket: Buffer.from('fake-ticket'),
        transportParams: Buffer.from('fake-params'),
      },
      serverCertificateHashes: [{ algorithm: 'sha-256', value: validEc.sha256 }],
    }), { code: 'ERR_INVALID_ARG_VALUE' });

    // Empty serverCertificateHashes list falls back to standard Web PKI
    {
      const session = await connect(address, {
        alpn: 'quic-test',
        serverCertificateHashes: [],
      });
      await assert.rejects(session.opened, Error);
      await session.close().catch(() => {});
    }
    {
      const session = await connect(address, {
        alpn: 'quic-test',
        ca: [validEc.cert],
        servername: 'wrong-hostname.invalid',
        serverCertificateHashes: [],
      });
      await session.opened;
      await session.close();
    }

    // 2. Valid ECDSA P-256 cert succeeds in 'auto' mode (default), even if
    //    caller mutates the Uint8Array after connect().
    {
      const mutable = new Uint8Array(validEc.sha256);
      const session = await connect(address, {
        alpn: 'quic-test',
        servername: 'other-host.example',
        serverCertificateHashes: [
          { algorithm: 'SHA-256', value: mutable },
        ],
      });
      mutable.fill(0);
      await session.opened;
      await session.close();
    }

    // 3. Valid ECDSA P-256 cert succeeds in 'strict' mode with SHA-384,
    //    SHA-512, ArrayBuffer, and DataView with non-zero byteOffset.
    {
      const session = await connect(address, {
        alpn: 'quic-test',
        verifyPeer: 'strict',
        serverCertificateHashes: [
          { algorithm: 'sha-384', value: validEc.sha384 },
        ],
      });
      await session.opened;
      await session.close();
    }
    {
      const padded = new Uint8Array(4 + validEc.sha512.length + 4);
      padded.set(validEc.sha512, 4);
      const dv = new DataView(padded.buffer, 4, validEc.sha512.length);
      const session = await connect(address, {
        alpn: 'quic-test',
        serverCertificateHashes: [{ algorithm: 'sha-512', value: dv }],
      });
      await session.opened;
      await session.close();
    }
    {
      const ab = validEc.sha256.buffer.slice(
        validEc.sha256.byteOffset,
        validEc.sha256.byteOffset + validEc.sha256.byteLength,
      );
      const session = await connect(address, {
        alpn: 'quic-test',
        serverCertificateHashes: [{ algorithm: 'sha-256', value: ab }],
      });
      await session.opened;
      await session.close();
    }

    // 4. Wrong hash fails in 'auto' mode (and does NOT fall back to PKI)
    {
      const session = await connect(address, {
        alpn: 'quic-test',
        ca: [validEc.cert],
        serverCertificateHashes: [{ algorithm: 'sha-256', value: wrongHash }],
      });
      await assert.rejects(session.opened, Error);
      await session.close().catch(() => {});
    }

    // 5. Wrong hash fails in 'strict' mode
    {
      const session = await connect(address, {
        alpn: 'quic-test',
        verifyPeer: 'strict',
        serverCertificateHashes: [{ algorithm: 'sha-256', value: wrongHash }],
      });
      await assert.rejects(session.opened, Error);
      await session.close().catch(() => {});
    }

    // 6. Non-empty list with only unknown algorithms fails (even with valid hash bytes)
    {
      const session = await connect(address, {
        alpn: 'quic-test',
        ca: [validEc.cert],
        serverCertificateHashes: [
          { algorithm: 'unknown', value: validEc.sha256 },
        ],
      });
      await assert.rejects(session.opened, Error);
      await session.close().catch(() => {});
    }
  }));

  // 7. Ed25519 certificate is allowed (BoringSSL does not support Ed25519
  //    certificates in TLS handshakes).
  if (!isBoringSSL) {
    await withQuicServer(validEd25519, mustCall(async (address) => {
      const session = await connect(address, {
        alpn: 'quic-test',
        serverCertificateHashes: [
          { algorithm: 'sha-256', value: validEd25519.sha256 },
        ],
      });
      await session.opened;
      await session.close();
    }));
  }

  // 8. Custom certificate requirement rejections (> 14 days, expired,
  //    not-yet-valid, RSA)
  for (const badCert of [tooLongEc, expiredEc, notYetValidEc, rsaCert]) {
    await withQuicServer(badCert, mustCall(async (address) => {
      const session = await connect(address, {
        alpn: 'quic-test',
        serverCertificateHashes: [
          { algorithm: 'sha-256', value: badCert.sha256 },
        ],
      });
      await assert.rejects(session.opened, Error);
      await session.close().catch(() => {});
    }));
  }
}

main().then(mustCall());

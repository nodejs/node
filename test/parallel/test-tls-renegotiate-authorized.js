'use strict';

// `authorized` describes the client certificate of a connection's most recent
// handshake. A client that connected with a trusted certificate must not keep
// `authorized: true` after renegotiating to one that fails verification.

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

common.skipIfFFIMissing();

if (common.isWindows)
  common.skip('dlopen(null) is not supported on Windows');

if (require('../common/crypto').isBoringSSL)
  common.skip('BoringSSL servers do not support renegotiation');

const assert = require('node:assert');
const net = require('node:net');
const tls = require('node:tls');
const fixtures = require('../common/fixtures');
const { dlopen } = require('node:ffi');

// Node's own OpenSSL, driven directly: Node's client can't change its
// certificate mid-connection, which is the whole attack.
const { functions: ssl } = dlopen(null, {
  TLS_client_method: { arguments: [], return: 'pointer' },
  SSL_CTX_new: { arguments: ['pointer'], return: 'pointer' },
  SSL_CTX_free: { arguments: ['pointer'], return: 'void' },
  SSL_new: { arguments: ['pointer'], return: 'pointer' },
  SSL_free: { arguments: ['pointer'], return: 'void' },
  SSL_use_certificate_file: { arguments: ['pointer', 'string', 'i32'], return: 'i32' },
  SSL_use_PrivateKey_file: { arguments: ['pointer', 'string', 'i32'], return: 'i32' },
  SSL_set_bio: { arguments: ['pointer', 'pointer', 'pointer'], return: 'void' },
  SSL_set_connect_state: { arguments: ['pointer'], return: 'void' },
  SSL_do_handshake: { arguments: ['pointer'], return: 'i32' },
  SSL_renegotiate: { arguments: ['pointer'], return: 'i32' },
  BIO_s_mem: { arguments: [], return: 'pointer' },
  BIO_new: { arguments: ['pointer'], return: 'pointer' },
  BIO_read: { arguments: ['pointer', 'buffer', 'i32'], return: 'i32' },
  BIO_write: { arguments: ['pointer', 'buffer', 'i32'], return: 'i32' },
});

// A TLS client over memory BIOs, with a plain socket carrying the records.
class Client {
  constructor(port) {
    this.ctx = ssl.SSL_CTX_new(ssl.TLS_client_method());
    this.ssl = ssl.SSL_new(this.ctx);
    this.rbio = ssl.BIO_new(ssl.BIO_s_mem());
    this.wbio = ssl.BIO_new(ssl.BIO_s_mem());
    ssl.SSL_set_bio(this.ssl, this.rbio, this.wbio);
    ssl.SSL_set_connect_state(this.ssl);
    this.socket = net.connect(port);
    this.reader = this.socket[Symbol.asyncIterator]();
  }

  // Presented from the next handshake on.
  useCertificate(name) {
    const file = (kind) => fixtures.path('keys', `${name}-${kind}.pem`);
    if (ssl.SSL_use_certificate_file(this.ssl, file('cert'), 1) !== 1 ||
        ssl.SSL_use_PrivateKey_file(this.ssl, file('key'), 1) !== 1) {
      throw new Error(`could not load the ${name} certificate`);
    }
  }

  async handshake() {
    const buf = Buffer.alloc(16384);
    while (ssl.SSL_do_handshake(this.ssl) !== 1) {
      for (let n; (n = ssl.BIO_read(this.wbio, buf, buf.length)) > 0;)
        this.socket.write(Buffer.from(buf.subarray(0, n)));
      const { value, done } = await this.reader.next();
      if (done) throw new Error('connection closed during the handshake');
      ssl.BIO_write(this.rbio, value, value.length);
    }
  }

  renegotiate() {
    if (ssl.SSL_renegotiate(this.ssl) !== 1) throw new Error('renegotiate failed');
    return this.handshake();
  }

  close() {
    this.socket.end();
    ssl.SSL_free(this.ssl);
    ssl.SSL_CTX_free(this.ctx);
  }
}

const server = tls.createServer({
  key: fixtures.readKey('agent2-key.pem'),
  cert: fixtures.readKey('agent2-cert.pem'),
  ca: fixtures.readKey('ca1-cert.pem'),
  requestCert: true,
  // The application checks `authorized` itself.
  rejectUnauthorized: false,
  // TLS 1.3 has no renegotiation.
  maxVersion: 'TLSv1.2',
  allowRenegotiation: true,
}, common.mustCall((socket) => {
  const seen = [];
  const record = () => {
    seen.push([socket.authorized, socket.getPeerCertificate().subject.CN]);
  };
  record();
  socket.on('secure', record);
  socket.on('close', common.mustCall(() => {
    assert.deepStrictEqual(seen, [
      [true, 'agent1'],
      [false, 'agent3'],
      [true, 'agent1'],
    ]);
    server.close();
  }));
  socket.resume();
}));

server.listen(0, common.mustCall(async () => {
  const client = new Client(server.address().port);
  // agent1's certificate is issued by ca1, which the server trusts; agent3's
  // by ca2, which it doesn't.
  client.useCertificate('agent1');
  await client.handshake();
  client.useCertificate('agent3');
  await client.renegotiate();
  client.useCertificate('agent1');
  await client.renegotiate();
  client.close();
}));

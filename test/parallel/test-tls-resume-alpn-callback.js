'use strict';

// An ALPNCallback can choose the context of a connection with setKeyCert(), so
// sessions may only be resumed for the same ALPN protocols, and the second
// ClientHello after a HelloRetryRequest must offer the same ones. A
// renegotiation may omit them.

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('node:assert');
const { createECDH, randomBytes } = require('node:crypto');
const { once } = require('node:events');
const net = require('node:net');
const tls = require('node:tls');
const { isBoringSSL } = require('../common/crypto');
const fixtures = require('../common/fixtures');

const key = fixtures.readKey('agent2-key.pem');
const cert = fixtures.readKey('agent2-cert.pem');

// What the server saw for each connection it accepted, in order.
const seen = [];

const server = tls.createServer({
  key,
  cert,
  ALPNCallback({ protocols }) {
    return protocols[0];
  },
}, (socket) => {
  seen.push({ alpn: socket.alpnProtocol, reused: socket.isSessionReused() });
  socket.end();
});

function connect(options) {
  return new Promise((resolve, reject) => {
    let session;
    const socket = tls.connect({
      port: server.address().port,
      rejectUnauthorized: false,
      ...options,
    });
    socket.on('session', (s) => {
      session ??= s;
    });
    socket.on('error', reject);
    socket.on('close', () => resolve(session));
    socket.resume();
  });
}

const u16 = (n) => Buffer.from([n >> 8, n & 0xff]);
const vec8 = (b) => Buffer.concat([Buffer.from([b.length]), b]);
const vec16 = (b) => Buffer.concat([u16(b.length), b]);
const extension = (type, data) => Buffer.concat([u16(type), vec16(data)]);

// A TLS 1.3 ClientHello. Without a key share the server answers with a
// HelloRetryRequest.
function clientHello(random, sessionId, protocol, keyShare) {
  const share = keyShare ?
    Buffer.concat([u16(0x0017), vec16(keyShare)]) :
    Buffer.alloc(0);
  const extensions = [
    extension(10, vec16(u16(0x0017))),  // supported_groups: secp256r1
    extension(13, vec16(Buffer.concat([u16(0x0804), u16(0x0403)]))),
    extension(43, vec8(u16(0x0304))),   // supported_versions: TLS 1.3
    extension(51, vec16(share)),        // key_share
  ];
  if (protocol !== undefined) {
    extensions.push(extension(16, vec16(vec8(Buffer.from(protocol)))));
  }
  const body = Buffer.concat([
    u16(0x0303), random, vec8(sessionId),
    vec16(u16(0x1301)), Buffer.from([1, 0]),
    vec16(Buffer.concat(extensions)),
  ]);
  const message = Buffer.concat([Buffer.from([1, 0]), u16(body.length), body]);
  return Buffer.concat([Buffer.from([22, 3, 3]), vec16(message)]);
}

// Resolves with the type of the record answering the second ClientHello.
async function retry(first, second) {
  const random = randomBytes(32);
  const sessionId = randomBytes(32);
  const socket = net.connect(server.address().port);
  socket.on('error', () => {});
  const failed = once(server, 'tlsClientError');

  socket.write(clientHello(random, sessionId, first));
  const [hello] = await once(socket, 'data');
  assert.strictEqual(hello[0], 22);

  const keyShare = createECDH('prime256v1').generateKeys();
  socket.write(clientHello(random, sessionId, second, keyShare));
  let type;
  for await (const chunk of socket) {
    // Skip a compatibility change_cipher_spec record.
    const offset = chunk[0] === 20 ? 6 : 0;
    if (chunk.length > offset) {
      type = chunk[offset];
      break;
    }
  }
  socket.destroy();
  await failed;
  return type;
}

// An OpenSSL client leaves the ALPN extension out when renegotiating. That is
// allowed, and the callback is not invoked again.
async function renegotiate() {
  const renegotiating = tls.createServer({
    key,
    cert,
    allowRenegotiation: true,
    ALPNCallback: common.mustCall(({ protocols }) => protocols[0]),
  }, common.mustCall((socket) => socket.resume()));
  await new Promise((resolve) => renegotiating.listen(0, resolve));

  const client = tls.connect({
    port: renegotiating.address().port,
    rejectUnauthorized: false,
    maxVersion: 'TLSv1.2',
    ALPNProtocols: ['a'],
    allowRenegotiation: true,
  });
  client.resume();
  await once(client, 'secureConnect');
  assert.strictEqual(client.alpnProtocol, 'a');
  await new Promise((resolve, reject) => {
    client.once('error', reject);
    const started = client.renegotiate({ rejectUnauthorized: false }, (err) => {
      if (err) reject(err); else resolve();
    });
    assert.strictEqual(started, true);
  });
  client.destroy();
  renegotiating.close();
}

server.listen(0, common.mustCall(async () => {
  for (const maxVersion of ['TLSv1.2', 'TLSv1.3']) {
    seen.length = 0;
    const a = await connect({ ALPNProtocols: ['a'], maxVersion });
    const none = await connect({ maxVersion });
    assert.ok(a);
    assert.ok(none);

    await connect({ ALPNProtocols: ['a'], maxVersion, session: a });
    await connect({ maxVersion, session: none });

    // A different offer gets a full handshake instead.
    await connect({ ALPNProtocols: ['b'], maxVersion, session: a });
    await connect({ ALPNProtocols: ['a', 'b'], maxVersion, session: a });
    await connect({ maxVersion, session: a });
    await connect({ ALPNProtocols: ['a'], maxVersion, session: none });

    // The order of the offered protocols matters too.
    const ab = await connect({ ALPNProtocols: ['a', 'b'], maxVersion });
    assert.ok(ab);
    await connect({ ALPNProtocols: ['a', 'b'], maxVersion, session: ab });
    await connect({ ALPNProtocols: ['b', 'a'], maxVersion, session: ab });

    assert.deepStrictEqual(seen, [
      { alpn: 'a', reused: false },
      { alpn: false, reused: false },
      { alpn: 'a', reused: true },
      { alpn: false, reused: true },
      { alpn: 'b', reused: false },
      { alpn: 'a', reused: false },
      { alpn: false, reused: false },
      { alpn: 'a', reused: false },
      { alpn: 'a', reused: false },
      { alpn: 'a', reused: true },
      { alpn: 'b', reused: false },
    ], maxVersion);
  }

  if (!isBoringSSL) {
    assert.strictEqual(await retry('a', 'a'), 22);  // ServerHello
    assert.strictEqual(await retry('a', 'b'), 21);  // Alert
    assert.strictEqual(await retry('a', undefined), 21);
    assert.strictEqual(await retry(undefined, 'a'), 21);
    await renegotiate();
  }

  server.close();
}));

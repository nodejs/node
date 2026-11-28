// Flags: --experimental-dtls --no-warnings

// Test: the server's psk callback and DTLS 1.3 ClientHellos from peers that
// have not completed the cookie exchange.
//
// A first ClientHello can come from anyone who can reach the port, from any
// address they care to claim, so application code run for it is code anyone
// can run on the server. The callback is not asked for one when the server
// has a certificate -- OpenSSL answers the first ClientHello with a
// HelloRetryRequest without the key -- and is asked once the cookie comes
// back. A server without a certificate cannot answer without the key; its
// callback is asked about the first identity offered alone, once per
// ClientHello, rather than about each of up to sixteen.
//
// Answering without the key also means OpenSSL choosing a signature
// algorithm for the certificate, which fails if the client offers none it
// can use. Such a ClientHello is processed again with the callback asked, so
// a client that wants only the pre-shared key is still served.
//
// The first ClientHellos here are a real client's, captured, and then edited
// and sent from a plain UDP socket. Changing one invalidates its binder, the
// HMAC over the ClientHello that proves the client holds the key, so the
// binder is computed again from the key: OpenSSL checks it in the first
// ClientHello whenever it has the key.

import { hasCrypto, mustCall, mustNotCall, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import { once } from 'node:events';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { createHash, createHmac } = await import('node:crypto');
const { createSocket } = await import('node:dgram');
const { connect, listen } = await import('node:dtls');

const HOST = '127.0.0.1';
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };
const KEY = Buffer.alloc(32, 0x42);
const IDENTITY = 'device-42';
const CERT = {
  cert: fixtures.readKey('agent1-cert.pem'),
  key: fixtures.readKey('agent1-key.pem'),
};

const EXT_SIGNATURE_ALGORITHMS = 13;
const EXT_PRE_SHARED_KEY = 41;

// --- ClientHello surgery ---------------------------------------------------

const u8 = (n) => Buffer.from([n]);
const u16 = (n) => Buffer.from([n >> 8, n & 0xff]);
const u24 = (n) => Buffer.from([n >> 16, (n >> 8) & 0xff, n & 0xff]);

// A datagram holding one record holding a whole ClientHello, split into the
// fields before the extensions and the extensions themselves.
function parse(datagram) {
  assert.strictEqual(datagram[0], 22);
  const hs = datagram.subarray(13);
  assert.strictEqual(hs[0], 1);
  const length = hs.readUIntBE(1, 3);
  assert.strictEqual(hs.readUIntBE(6, 3), 0);
  assert.strictEqual(hs.readUIntBE(9, 3), length);
  const body = hs.subarray(12, 12 + length);
  let off = 2 + 32;
  off += 1 + body[off];  // legacy_session_id
  off += 1 + body[off];  // legacy_cookie
  off += 2 + body.readUInt16BE(off);  // cipher_suites
  off += 1 + body[off];  // legacy_compression_methods
  const prefix = body.subarray(0, off);
  const exts = [];
  const end = off + 2 + body.readUInt16BE(off);
  for (off += 2; off < end;) {
    const type = body.readUInt16BE(off);
    const len = body.readUInt16BE(off + 2);
    exts.push({ type, data: body.subarray(off + 4, off + 4 + len) });
    off += 4 + len;
  }
  return { record: datagram.subarray(0, 13), prefix, exts };
}

// HKDF-Expand-Label with DTLS 1.3's "dtls13" prefix (RFC 9147 section 5.9),
// for outputs no longer than the hash.
function expandLabel(hash, secret, label, context, length) {
  const full = Buffer.from(`dtls13${label}`);
  const info = Buffer.concat([
    u16(length), u8(full.length), full, u8(context.length), context,
  ]);
  return createHmac(hash, secret)
    .update(Buffer.concat([info, u8(1)])).digest().subarray(0, length);
}

// The binder for an external pre-shared key over a ClientHello truncated
// before its binders (RFC 8446 section 4.2.11.2), with the handshake header
// as RFC 9147 section 5.2 has transcripts take it: type and length only.
function binder(hash, key, truncated) {
  const size = createHash(hash).digest().length;
  const early = createHmac(hash, Buffer.alloc(size)).update(key).digest();
  const binderKey = expandLabel(hash, early, 'ext binder',
                                createHash(hash).digest(), size);
  const finished = expandLabel(hash, binderKey, 'finished',
                               Buffer.alloc(0), size);
  return createHmac(hash, finished)
    .update(createHash(hash).update(truncated).digest()).digest();
}

// Put a ClientHello back together. `psk`, if given, replaces the
// pre_shared_key extension -- which stays last, as it must -- with these
// identities; the binder of `bind`, an index, is computed with KEY and
// SHA-256, and the others are filler of the right length.
function build({ record, prefix, exts }, { psk, bind } = {}) {
  let pskData;
  let bindersLength = 0;
  if (psk !== undefined) {
    const ids = Buffer.concat(psk.map((id) => {
      const bytes = Buffer.from(id);
      return Buffer.concat([u16(bytes.length), bytes, Buffer.alloc(4)]);
    }));
    const binders = Buffer.concat(psk.map(() => Buffer.concat([
      u8(32), Buffer.alloc(32, 0xee),
    ])));
    bindersLength = 2 + binders.length;
    pskData = Buffer.concat([u16(ids.length), ids, u16(binders.length),
                             binders]);
  }
  const list = exts.map(({ type, data }) => {
    if (type === EXT_PRE_SHARED_KEY && pskData !== undefined) data = pskData;
    return Buffer.concat([u16(type), u16(data.length), data]);
  });
  const extBytes = Buffer.concat(list);
  const body = Buffer.concat([prefix, u16(extBytes.length), extBytes]);
  if (bind !== undefined) {
    const truncated = Buffer.concat([
      u8(1), u24(body.length), body.subarray(0, body.length - bindersLength),
    ]);
    const mac = binder('sha256', KEY, truncated);
    // Binder `bind` sits after the binders length and the ones before it.
    mac.copy(body, body.length - bindersLength + 2 + bind * 33 + 1);
  }
  const hs = Buffer.concat([
    u8(1), u24(body.length), u16(0), u24(0), u24(body.length), body,
  ]);
  const header = Buffer.from(record);
  header.writeUInt16BE(hs.length, 11);
  return Buffer.concat([header, hs]);
}

// The first ClientHello a DTLS 1.3 client offering KEY sends, taken by a
// plain socket standing in for the server. One X25519 key share keeps it to
// one datagram.
async function captureClientHello(options = {}) {
  const capture = createSocket('udp4');
  capture.bind(0, HOST);
  await once(capture, 'listening');
  const captured = once(capture, 'message');
  const client = connect(HOST, capture.address().port, {
    psk: { identity: IDENTITY, key: KEY }, ecdhCurve: 'X25519', ...V13,
    ...options,
  });
  const [datagram] = await captured;
  client.destroy();
  await assert.rejects(client.opened, /closed before the handshake completed/);
  capture.close();
  return parse(datagram);
}

// What the server answers a datagram with: 'hrr' for a HelloRetryRequest,
// or an alert's description.
const kHRRRandomPrefix = Buffer.from('cf21ad74e59a6111', 'hex');
async function answer(port, datagram) {
  const socket = createSocket('udp4');
  socket.bind(0, HOST);
  await once(socket, 'listening');
  const reply = once(socket, 'message');
  socket.send(datagram, port, HOST);
  const [msg] = await reply;
  socket.close();
  if (msg[0] === 21) return { alert: msg[14] };
  assert.strictEqual(msg[0], 22);
  assert.strictEqual(msg[13], 2);
  assert.ok(msg.subarray(27, 35).equals(kHRRRandomPrefix),
            'a ServerHello, not a HelloRetryRequest');
  return 'hrr';
}

const ALERT_DECRYPT_ERROR = 51;
const ALERT_HANDSHAKE_FAILURE = 40;

// A server whose callback records what it is asked.
function server(options) {
  const asked = [];
  const endpoint = listen(mustNotCall(), {
    host: HOST, port: 0, ...V13, ...options,
    psk: (identity) => {
      asked.push(identity);
      return identity === IDENTITY ? KEY : undefined;
    },
  });
  return { endpoint, port: endpoint.address.port, asked };
}

// --- Cases ------------------------------------------------------------------

const hello = await captureClientHello();

// The captured ClientHello as it was sent. A server with a certificate
// answers it without asking the callback.
{
  const { endpoint, port, asked } = server(CERT);
  assert.strictEqual(await answer(port, build(hello)), 'hrr');
  assert.deepStrictEqual(asked, []);
  await endpoint.close();
}

// Without a signature_algorithms extension, which a client that wants only a
// pre-shared key need not send, OpenSSL cannot answer with the certificate.
// The ClientHello is processed again with the key, and answered. Only the
// HelloRetryRequest is sent: the first attempt's alert would have ended the
// handshake.
{
  const { endpoint, port, asked } = server(CERT);
  const edited = {
    ...hello,
    exts: hello.exts.filter(({ type }) => type !== EXT_SIGNATURE_ALGORITHMS),
  };
  const datagram = build(edited, { psk: [IDENTITY], bind: 0 });
  assert.strictEqual(await answer(port, datagram), 'hrr');
  assert.deepStrictEqual(asked, [IDENTITY]);
  await endpoint.close();
}

// Likewise signature algorithms of which none suits the certificate: only
// Ed448, for an RSA key.
{
  const { endpoint, port, asked } = server(CERT);
  const edited = {
    ...hello,
    exts: hello.exts.map((ext) => (ext.type === EXT_SIGNATURE_ALGORITHMS ?
      { type: ext.type, data: Buffer.from([0, 2, 0x08, 0x08]) } : ext)),
  };
  const datagram = build(edited, { psk: [IDENTITY], bind: 0 });
  assert.strictEqual(await answer(port, datagram), 'hrr');
  assert.deepStrictEqual(asked, [IDENTITY]);
  await endpoint.close();
}

// Sixteen identities, none known. A server with a certificate asks about
// none of them; one without asks about the first alone, and refuses the
// client.
{
  const identities = Array.from({ length: 16 }, (_, i) => `unknown-${i}`);
  const datagram = build(hello, { psk: identities });

  const withCert = server(CERT);
  assert.strictEqual(await answer(withCert.port, datagram), 'hrr');
  assert.deepStrictEqual(withCert.asked, []);
  await withCert.endpoint.close();

  const pskOnly = server({});
  assert.deepStrictEqual(await answer(pskOnly.port, datagram),
                         { alert: ALERT_DECRYPT_ERROR });
  assert.deepStrictEqual(pskOnly.asked, ['unknown-0']);
  await pskOnly.endpoint.close();
}

// A failure the key would not have prevented is not retried: a client
// offering no cipher suite the server has is refused, and the callback is
// not asked.
{
  const only128 = await captureClientHello({
    ciphers: 'TLS_AES_128_GCM_SHA256',
  });
  const { endpoint, port, asked } = server({
    ...CERT, ciphers: 'TLS_AES_256_GCM_SHA384',
  });
  assert.deepStrictEqual(await answer(port, build(only128)),
                         { alert: ALERT_HANDSHAKE_FAILURE });
  assert.deepStrictEqual(asked, []);
  await endpoint.close();
}

// A server with a certificate whose callback throws. The callback now runs
// for the ClientHello carrying the cookie, which has a session to report
// to, rather than for the first: the exception is the session's, not the
// endpoint's, and the handshake goes on with the certificate -- which this
// client, trusting no CA, then rejects -- instead of stalling.
{
  const boom = new Error('boom');
  const failed = Promise.withResolvers();
  const endpoint = listen(mustCall((session) => {
    session.onerror = (err) => failed.resolve(err);
  }), {
    host: HOST, port: 0, ...V13, ...CERT,
    psk: mustCall(() => { throw boom; }),
  });
  endpoint.onerror = mustNotCall();
  const client = connect(HOST, endpoint.address.port, {
    psk: { identity: IDENTITY, key: KEY }, ...V13,
  });
  await assert.rejects(client.opened, /certificate/);
  await assert.rejects(client.closed, /certificate/);
  assert.strictEqual(await failed.promise, boom);
  await endpoint.close();
}

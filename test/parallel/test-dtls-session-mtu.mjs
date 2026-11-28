// Flags: --experimental-dtls --no-warnings

// Test: session.mtu reads and changes the MTU of a live session, under DTLS
// 1.2 and 1.3.
//
// A relay between client and server measures the datagrams each side puts
// on the wire. Changing the MTU part way through the handshake applies to
// every handshake record written afterwards, first transmissions and
// retransmissions alike: OpenSSL keeps an unfragmented copy of each message
// and fragments it again, against the MTU of the moment, whenever it
// retransmits.

import { hasCrypto, mustCall, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import dgram from 'node:dgram';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { connect, listen } = await import('node:dtls');

const HOST = '127.0.0.1';
const cert = fixtures.readKey('agent1-cert.pem');
const key = fixtures.readKey('agent1-key.pem');
const ca = fixtures.readKey('ca1-cert.pem');

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

const kServerHello = 2;

// The ServerHello.random that marks a DTLS 1.3 HelloRetryRequest
// (RFC 8446 section 4.1.3); only the start of it is compared.
const kHRRRandomPrefix = Buffer.from('cf21ad74e59a6111', 'hex');

// True if the datagram starts with a ServerHello that is not a
// HelloRetryRequest. ServerHello is sent in plaintext in both versions.
function isServerHello(msg) {
  return msg.length >= 35 && msg[0] === 22 && msg[13] === kServerHello &&
    !msg.subarray(27, 35).equals(kHRRRandomPrefix);
}

// A relay that hands each datagram to `filter(direction, msg)` and forwards
// it unless that returns false. direction is 'c2s' or 's2c'.
async function relay(serverPort, filter) {
  const socket = dgram.createSocket('udp4');
  let clientAddr;
  socket.on('message', (msg, rinfo) => {
    if (rinfo.port === serverPort) {
      if (filter('s2c', msg) !== false && clientAddr !== undefined) {
        socket.send(msg, clientAddr.port, clientAddr.address);
      }
    } else {
      clientAddr = rinfo;
      if (filter('c2s', msg) !== false) {
        socket.send(msg, serverPort, HOST);
      }
    }
  });
  await new Promise((resolve) => socket.bind(0, HOST, resolve));
  return socket;
}

// A server that asks for a client certificate, so the client's second
// flight is a certificate chain several times any MTU used here, and that
// sends its CA with its own certificate for the same reason.
function server(versions, onsession = () => {}, extra = {}) {
  return listen(onsession, {
    cert: Buffer.concat([cert, ca]),
    key,
    ca: [ca],
    requestCert: true,
    host: HOST,
    port: 0,
    ...versions,
    ...extra,
  });
}

function client(port, versions, extra = {}) {
  return connect(HOST, port, {
    servername: 'agent1',
    ca: [ca],
    cert: Buffer.concat([cert, ca]),
    key,
    ...versions,
    ...extra,
  });
}

for (const versions of [V12, V13]) {
  const v = versions.maxVersion;

  // Sessions start with the MTU they were created with: the option, or the
  // 1200 byte default. A server session inherits its endpoint's.
  {
    const endpoint = server(versions, mustCall((session) => {
      assert.strictEqual(session.mtu, 700);
    }), { mtu: 700 });
    const c = client(endpoint.address.port, versions);
    assert.strictEqual(c.mtu, 1200);
    await c.opened;
    await c.close();
    await endpoint.close();

    const c2 = client(1, versions, { mtu: 900 });
    assert.strictEqual(c2.mtu, 900);
    c2.destroy();
    await assert.rejects(c2.opened, /closed before the handshake completed/);
  }

  // Lowering the client's MTU between flights: everything it sends after
  // the server's ServerHello arrives fits the new MTU. The client's flight
  // there is its certificate chain, which went out in 1200 byte datagrams
  // before (see test-dtls-mtu-record-framing.mjs), so it has to be split.
  // Also changed before the handshake has finished, which is allowed.
  {
    const endpoint = server(versions);
    let c;
    let lowered = false;
    const after = [];
    const socket = await relay(endpoint.address.port, (dir, msg) => {
      if (dir === 's2c' && !lowered && isServerHello(msg)) {
        c.mtu = 300;
        lowered = true;
      } else if (dir === 'c2s' && lowered) {
        after.push(msg.length);
      }
    });
    c = client(socket.address().port, versions);
    await c.opened;
    assert.strictEqual(c.mtu, 300);
    assert.deepStrictEqual(after.filter((n) => n > 300), [],
                           `${v}: sent [${after}] after lowering to 300`);
    const total = after.reduce((a, b) => a + b, 0);
    assert.ok(total > 1000, `${v}: only ${total} bytes after lowering`);
    await c.close();
    await endpoint.close();
    socket.close();
  }

  // Raising it: the same flight now goes out in datagrams larger than the
  // MTU the session started with.
  {
    const endpoint = server(versions);
    let c;
    let raised = false;
    const before = [];
    const after = [];
    const socket = await relay(endpoint.address.port, (dir, msg) => {
      if (dir === 's2c' && !raised && isServerHello(msg)) {
        c.mtu = 1400;
        raised = true;
      } else if (dir === 'c2s') {
        (raised ? after : before).push(msg.length);
      }
    });
    c = client(socket.address().port, versions, { mtu: 300 });
    await c.opened;
    assert.deepStrictEqual(before.filter((n) => n > 300), [],
                           `${v}: sent [${before}] before raising`);
    assert.ok(after.some((n) => n > 300), `${v}: sent [${after}]`);
    assert.deepStrictEqual(after.filter((n) => n > 1400), [],
                           `${v}: sent [${after}] after raising to 1400`);
    await c.close();
    await endpoint.close();
    socket.close();
  }

  // A retransmission is fragmented to the MTU in force when it is sent, not
  // the one the original went out under. The relay drops the server's first
  // ServerHello and lowers the server session's MTU at that moment; the rest
  // of that flight was already written at 1200, and everything from the
  // retransmitted ServerHello on must fit 300. Under DTLS 1.3 the flight has
  // gone out before the session is announced, so the retransmission is the
  // only way a change made in the listen() callback reaches it.
  {
    let serverSession;
    const endpoint = server(versions, (session) => {
      serverSession = session;
    }, { initialRetransmitTimeout: 100 });
    let state = 'waiting';
    const original = [];
    const retransmitted = [];
    const socket = await relay(endpoint.address.port, (dir, msg) => {
      if (dir !== 's2c') return true;
      if (state === 'waiting' && isServerHello(msg)) {
        serverSession.mtu = 300;
        state = 'dropped';
        return false;
      }
      if (state === 'dropped' && isServerHello(msg)) state = 'retransmitted';
      if (state === 'dropped') original.push(msg.length);
      if (state === 'retransmitted') retransmitted.push(msg.length);
      return true;
    });
    const c = client(socket.address().port, versions);
    await c.opened;
    assert.ok(serverSession.stats.retransmitCount >= 1n);
    assert.ok(original.some((n) => n > 300),
              `${v}: first transmission [${original}]`);
    assert.deepStrictEqual(retransmitted.filter((n) => n > 300), [],
                           `${v}: retransmitted [${retransmitted}]`);
    const total = retransmitted.reduce((a, b) => a + b, 0);
    assert.ok(total > 1000, `${v}: only ${total} bytes retransmitted`);
    await c.close();
    await endpoint.close();
    socket.close();
  }

  // Set in the listen() callback. A DTLS 1.2 session is announced before it
  // writes its first flight, so the whole flight fits; a DTLS 1.3 session is
  // announced once the cookie-bearing ClientHello has been processed, by
  // which time its flight has gone out at the endpoint's MTU.
  {
    const sizes = [];
    const endpoint = server(versions, (session) => { session.mtu = 300; });
    const socket = await relay(endpoint.address.port, (dir, msg) => {
      if (dir === 's2c') sizes.push(msg.length);
    });
    const c = client(socket.address().port, versions);
    await c.opened;
    const over = sizes.filter((n) => n > 300);
    if (versions === V12) {
      assert.deepStrictEqual(over, [], `${v}: sent [${sizes}]`);
    } else {
      assert.notDeepStrictEqual(over, [], `${v}: sent [${sizes}]`);
    }
    await c.close();
    await endpoint.close();
    socket.close();
  }

  // After the handshake. The MTU bounds handshake records only, so lowering
  // it does not stop application data larger than it from being sent: a
  // record is never split, and the datagram is fragmented by IP instead.
  {
    const { promise: received, resolve } = Promise.withResolvers();
    const endpoint = server(versions, (session) => {
      session.onmessage = (data) => resolve(data);
    });
    const c = client(endpoint.address.port, versions);
    await c.opened;
    c.mtu = 256;
    assert.strictEqual(c.mtu, 256);
    const payload = Buffer.alloc(1000, 'x');
    assert.strictEqual(c.send(payload), payload.length);
    assert.deepStrictEqual(await received, payload);

    // Validation: the same range and types as the mtu option.
    for (const bad of [255, 65536, 0, -1, 300.5, NaN]) {
      assert.throws(() => { c.mtu = bad; }, { code: 'ERR_OUT_OF_RANGE' });
    }
    for (const bad of ['300', null, undefined, 300n]) {
      assert.throws(() => { c.mtu = bad; }, { code: 'ERR_INVALID_ARG_TYPE' });
    }
    assert.strictEqual(c.mtu, 256);
    c.mtu = 65535;
    assert.strictEqual(c.mtu, 65535);

    // Once closed there is no session to change.
    await c.close();
    assert.strictEqual(c.mtu, undefined);
    assert.throws(() => { c.mtu = 1200; }, { code: 'ERR_INVALID_STATE' });
    await endpoint.close();
  }

  // And once destroyed.
  {
    const c = client(1, versions);
    c.destroy();
    assert.strictEqual(c.mtu, undefined);
    assert.throws(() => { c.mtu = 1200; }, { code: 'ERR_INVALID_STATE' });
    await assert.rejects(c.opened, /closed before the handshake completed/);
  }
}

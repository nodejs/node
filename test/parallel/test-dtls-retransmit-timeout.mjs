// Flags: --experimental-dtls --no-warnings

// Test: the initialRetransmitTimeout option sets how long a session waits
// before retransmitting a flight, on both the client (connect()) and the
// server (listen()), under DTLS 1.2 and 1.3.
//
// A relay between client and server drops the first transmission of one
// flight and times how long the retransmission takes to arrive. OpenSSL's
// default first timeout is one second, and it fires a timer at most 15ms
// early, so a retransmission arriving well inside that shows the option took
// effect, and one arriving after it shows the default is unchanged. The bounds
// are deliberately loose: the point is which side of a second it lands.
//
// The option only sets where a session starts. Once a flight has been
// answered without being retransmitted, the next starts at 1.5 times the
// round trip measured for it (RFC 9147 section 5.8.2), at least 50ms; a
// relay that delays every datagram shows that. Also checks that a DTLS 1.3
// client's lost KeyUpdate is retransmitted on the same schedule, that
// handshakeTimeout still ends a handshake on time when the retransmissions
// come quickly, and the option's validation.

import { hasCrypto, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import dgram from 'node:dgram';
import { performance } from 'node:perf_hooks';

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

const kClientHello = 1;
const kServerHello = 2;

// The ServerHello.random that marks a DTLS 1.3 HelloRetryRequest
// (RFC 8446 section 4.1.3); only the start of it is compared.
const kHRRRandomPrefix = Buffer.from('cf21ad74e59a6111', 'hex');

// The handshake message carried by the first record of a datagram, if that
// record is a plaintext handshake record -- which every ClientHello and
// ServerHello is.
function handshakeOf(msg) {
  if (msg.length < 25 || msg[0] !== 22) return null;
  const type = msg[13];
  const hrr = type === kServerHello && msg.length >= 35 &&
    msg.subarray(27, 35).equals(kHRRRandomPrefix);
  return {
    type: hrr ? 'hrr' : type,
    length: msg.readUIntBE(14, 3),
    seq: msg.readUInt16BE(17),
    offset: msg.readUIntBE(19, 3),
    fragmentLength: msg.readUIntBE(22, 3),
  };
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

// Drops the first transmission of the handshake message `type` sent in
// `direction` -- every fragment of it -- and resolves with the milliseconds
// from the last dropped fragment to the first fragment of the
// retransmission.
function dropFirstTransmission(direction, type) {
  const { promise, resolve } = Promise.withResolvers();
  let state = 'waiting';
  let droppedAt;
  const filter = (dir, msg) => {
    if (dir !== direction) return true;
    const hs = handshakeOf(msg);
    if (hs === null || hs.type !== type) return true;
    if (state === 'waiting' || state === 'dropping') {
      state = 'dropping';
      if (hs.offset + hs.fragmentLength === hs.length) {
        droppedAt = performance.now();
        state = 'dropped';
      }
      return false;
    }
    if (state === 'dropped' && hs.offset === 0) {
      state = 'done';
      resolve(performance.now() - droppedAt);
    }
    return true;
  };
  return { filter, elapsed: promise };
}

// The client's ClientHello: its first timer starts with the handshake.
for (const versions of [V12, V13]) {
  for (const initialRetransmitTimeout of [100, undefined]) {
    const endpoint = listen(() => {}, {
      cert, key, host: HOST, port: 0, ...versions,
    });
    const drop = dropFirstTransmission('c2s', kClientHello);
    const socket = await relay(endpoint.address.port, drop.filter);

    const client = connect(HOST, socket.address().port, {
      servername: 'agent1',
      ca: [ca],
      initialRetransmitTimeout,
      ...versions,
    });

    const elapsed = await drop.elapsed;
    await client.opened;
    const label = `${versions.maxVersion} client, ` +
      `initialRetransmitTimeout ${initialRetransmitTimeout}`;
    if (initialRetransmitTimeout === undefined) {
      assert.ok(elapsed >= 900, `${label}: retransmitted after ${elapsed}ms`);
    } else {
      assert.ok(elapsed >= 50 && elapsed < 900,
                `${label}: retransmitted after ${elapsed}ms`);
    }
    assert.ok(client.stats.retransmitCount >= 1n, label);

    await client.close();
    await endpoint.close();
    socket.close();
  }
}

// The server's ServerHello flight. Under DTLS 1.3 the HelloRetryRequest
// before it is sent from a pending handshake, which never retransmits, so the
// ServerHello itself is what is dropped in both versions. The relay also
// drops every ClientHello the client retransmits, so the retransmission is
// the server's own: nothing the client sends can prompt it. A longer timeout on
// the client would not do: its second ClientHello starts from the round trip
// measured for its first, at the 50ms floor here, whatever the option says.
for (const versions of [V12, V13]) {
  for (const initialRetransmitTimeout of [100, undefined]) {
    let serverSession;
    const endpoint = listen((session) => { serverSession = session; }, {
      cert, key, host: HOST, port: 0, initialRetransmitTimeout, ...versions,
    });
    const drop = dropFirstTransmission('s2c', kServerHello);
    const seen = new Set();
    const socket = await relay(endpoint.address.port, (direction, msg) => {
      if (direction === 'c2s') {
        const hs = handshakeOf(msg);
        if (hs?.type === kClientHello) {
          // A retransmission repeats the message sequence number.
          const fragment = `${hs.seq}:${hs.offset}`;
          if (seen.has(fragment)) return false;
          seen.add(fragment);
        }
      }
      return drop.filter(direction, msg);
    });

    const client = connect(HOST, socket.address().port, {
      servername: 'agent1',
      ca: [ca],
      ...versions,
    });

    const elapsed = await drop.elapsed;
    await client.opened;
    const label = `${versions.maxVersion} server, ` +
      `initialRetransmitTimeout ${initialRetransmitTimeout}`;
    if (initialRetransmitTimeout === undefined) {
      assert.ok(elapsed >= 900, `${label}: retransmitted after ${elapsed}ms`);
    } else {
      assert.ok(elapsed >= 50 && elapsed < 900,
                `${label}: retransmitted after ${elapsed}ms`);
    }
    assert.ok(serverSession.stats.retransmitCount >= 1n, label);

    await client.close();
    await endpoint.close();
    socket.close();
  }
}

// A DTLS 1.3 client's KeyUpdate that is lost while the client reads the
// server's tickets is retransmitted on the same schedule. The relay holds the
// server's tickets until the client's KeyUpdate has gone out, drops that,
// lets the tickets through, and times the retransmission: the next datagram
// from the client of the same size, as the client's ACKs of the tickets are
// larger. The handshake measured the round trip, a millisecond or so here, so
// the retransmission starts at the 50ms floor rather than at a second.
{
  const endpoint = listen(() => {}, {
    cert, key, host: HOST, port: 0, ...V13,
  });
  const front = dgram.createSocket('udp4');
  const back = dgram.createSocket('udp4');
  const { promise: elapsed, resolve } = Promise.withResolvers();
  let clientAddr;
  let stage = 0;
  const held = [];
  let keyUpdate;
  let droppedAt;
  const toClient = (msg) => front.send(msg, clientAddr.port, clientAddr.address);
  front.on('message', (msg, rinfo) => {
    clientAddr = rinfo;
    // The client's Finished: its first record under the handshake keys, a
    // unified header with epoch bits 2.
    if (stage === 0 && (msg[0] & 0xe3) === 0x22) stage = 1;
    if (stage === 3) {
      stage = 4;
      keyUpdate = msg;
      droppedAt = performance.now();
      for (const m of held) toClient(m);
      return;
    }
    if (stage === 4 && msg.length === keyUpdate.length) {
      stage = 5;
      resolve(performance.now() - droppedAt);
    }
    back.send(msg, endpoint.address.port, HOST);
  });
  back.on('message', (msg) => {
    // The server's ACK of the Finished goes through; the tickets after it
    // wait for the client's KeyUpdate.
    if (stage === 1) {
      stage = 2;
    } else if (stage === 2 || stage === 3) {
      stage = 3;
      held.push(msg);
      return;
    }
    toClient(msg);
  });
  front.bind(0, HOST);
  back.bind(0, HOST);
  await Promise.all([
    new Promise((resolve) => front.once('listening', resolve)),
    new Promise((resolve) => back.once('listening', resolve)),
  ]);

  const client = connect(HOST, front.address().port, {
    rejectUnauthorized: false, ...V13,
  });
  await client.opened;
  const update = client.updateKey({ requestPeer: true });
  const ms = await elapsed;
  await update;
  assert.ok(ms >= 45 && ms < 900, `KeyUpdate retransmitted after ${ms}ms`);

  await client.close();
  await endpoint.close();
  front.close();
  back.close();
}

// The client's second ClientHello, the one carrying the cookie, starts its
// timer at 1.5 times the round trip its first took. The relay delays every
// datagram by 100ms each way and drops the first transmission of the second
// ClientHello, so the retransmission comes about 300ms after it rather than
// a second.
for (const versions of [V12, V13]) {
  const DELAY = 100;
  const endpoint = listen(() => {}, {
    cert, key, host: HOST, port: 0, ...versions,
  });
  const serverPort = endpoint.address.port;
  const { promise: elapsed, resolve } = Promise.withResolvers();
  let hellos = 0;
  let droppedAt;
  const socket = dgram.createSocket('udp4');
  let clientAddr;
  socket.on('message', (msg, rinfo) => {
    if (rinfo.port === serverPort) {
      setTimeout(() => socket.send(msg, clientAddr.port, clientAddr.address),
                 DELAY);
      return;
    }
    clientAddr = rinfo;
    const hs = handshakeOf(msg);
    if (hs?.type === kClientHello && hs.offset === 0) {
      hellos++;
      if (hellos === 2) {
        droppedAt = performance.now();
        return;
      }
      if (hellos === 3) resolve(performance.now() - droppedAt);
    }
    setTimeout(() => socket.send(msg, serverPort, HOST), DELAY);
  });
  await new Promise((resolve) => socket.bind(0, HOST, resolve));

  const client = connect(HOST, socket.address().port, {
    servername: 'agent1', ca: [ca], ...versions,
  });
  const ms = await elapsed;
  await client.opened;
  const label = `${versions.maxVersion} measured round trip`;
  assert.ok(ms >= 250 && ms < 800, `${label}: retransmitted after ${ms}ms`);

  await client.close();
  await endpoint.close();
  socket.close();
}

// handshakeTimeout still ends the handshake on time. Nothing gets through,
// so the client retransmits on its own schedule -- after 50, 150 and 350ms --
// until the deadline at 500ms stops it, rather than retransmitting once more.
for (const versions of [V12, V13]) {
  const transmissions = [];
  const socket = dgram.createSocket('udp4');
  socket.on('message', (msg) => {
    const hs = handshakeOf(msg);
    if (hs?.type === kClientHello && hs.offset === 0) {
      transmissions.push(performance.now());
    }
  });
  await new Promise((resolve) => socket.bind(0, HOST, resolve));

  const start = performance.now();
  const client = connect(HOST, socket.address().port, {
    servername: 'agent1',
    ca: [ca],
    initialRetransmitTimeout: 50,
    handshakeTimeout: 500,
    ...versions,
  });
  await assert.rejects(client.opened, /DTLS handshake timeout/);
  const elapsed = performance.now() - start;
  await assert.rejects(client.closed, /DTLS handshake timeout/);

  assert.ok(elapsed >= 450, `${versions.maxVersion}: ended at ${elapsed}ms`);
  assert.ok(client.stats.retransmitCount >= 2n,
            `${versions.maxVersion}: ${client.stats.retransmitCount}`);
  assert.ok(client.stats.retransmitCount <= 4n,
            `${versions.maxVersion}: ${client.stats.retransmitCount}`);
  socket.close();
}

// Only a wake that retransmits is counted. libuv starts a timer from the
// event loop's cached time, which blocking JavaScript leaves behind, so the
// timer for the ClientHello fires early here and finds nothing due yet.
for (const versions of [V12, V13]) {
  const { promise: retransmitted, resolve } = Promise.withResolvers();
  let hellos = 0;
  const socket = dgram.createSocket('udp4');
  socket.on('message', (msg) => {
    const hs = handshakeOf(msg);
    if (hs?.type === kClientHello && hs.offset === 0 && ++hellos === 2) {
      resolve();
    }
  });
  await new Promise((resolve) => socket.bind(0, HOST, resolve));

  const blockedAt = performance.now();
  while (performance.now() - blockedAt < 300);
  const client = connect(HOST, socket.address().port, {
    rejectUnauthorized: false, initialRetransmitTimeout: 500, ...versions,
  });
  await retransmitted;
  assert.strictEqual(client.stats.retransmitCount, 1n, versions.maxVersion);

  client.destroy();
  await client.closed;
  socket.close();
}

// Validation, for both entry points.
for (const bad of [49, 60001, 0, -1]) {
  assert.throws(() => connect(HOST, 1, { initialRetransmitTimeout: bad }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => listen(() => {}, {
    cert, key, host: HOST, port: 0, initialRetransmitTimeout: bad,
  }), { code: 'ERR_OUT_OF_RANGE' });
}
for (const bad of [100.5, NaN]) {
  assert.throws(() => connect(HOST, 1, { initialRetransmitTimeout: bad }),
                { code: 'ERR_OUT_OF_RANGE' });
}
for (const bad of ['100', null, 100n]) {
  assert.throws(() => connect(HOST, 1, { initialRetransmitTimeout: bad }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => listen(() => {}, {
    cert, key, host: HOST, port: 0, initialRetransmitTimeout: bad,
  }), { code: 'ERR_INVALID_ARG_TYPE' });
}

// The bounds themselves are accepted.
for (const ok of [50, 60000]) {
  const endpoint = listen(() => {}, {
    cert, key, host: HOST, port: 0, initialRetransmitTimeout: ok,
  });
  await endpoint.close();
}

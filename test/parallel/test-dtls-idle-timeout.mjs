// Flags: --experimental-dtls --no-warnings

// Test: the idleTimeout option closes an open session that has heard nothing
// from its peer for that long, on a server (listen()) and a client
// (connect()), under DTLS 1.2 and 1.3.
//
// What counts as hearing from the peer is a record that authenticates. What
// the session sends itself does not, so a server writing to a peer that has
// gone away still closes; nor does a forged or replayed datagram, which anyone
// who can send to the server's port could produce, so the timeout cannot be
// held off by an off-path sender. The session closes as session.close()
// would: a close_notify, and `closed` resolves, since a quiet peer is not a
// failure.
//
// The timeout shares the session's retransmission timer, so an idle wake
// must not be counted as a retransmission. Timers here only make traffic;
// the bounds on elapsed time are loose, since the point is whether a session
// closed, and roughly when.

import { hasCrypto, mustNotCall, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import dgram from 'node:dgram';
import { once } from 'node:events';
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

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// How early a close may appear to come, measured from JavaScript: the
// session's clock is the event loop's, read when the datagram that was its
// last activity arrived, a little before JavaScript hears of it.
const SLACK = 50;

// A UDP relay standing in for the client's address, so the test can put
// datagrams of its own in front of the server. onClient sees each datagram
// from the client before it is forwarded.
async function relay(serverPort, onClient = () => {}) {
  const socket = dgram.createSocket('udp4');
  let client;
  socket.on('message', (msg, rinfo) => {
    if (rinfo.port === serverPort) {
      if (client) socket.send(msg, client.port, client.address);
      return;
    }
    client = rinfo;
    onClient(msg);
    socket.send(msg, serverPort, HOST);
  });
  socket.bind(0, HOST);
  await once(socket, 'listening');
  return {
    port: socket.address().port,
    inject(msg) { socket.send(msg, serverPort, HOST); },
    close() { socket.close(); },
  };
}

// A handshake, returning both sides once both have opened.
async function pair(versions, serverOptions = {}, clientOptions = {}) {
  const announced = Promise.withResolvers();
  const endpoint = listen((session) => announced.resolve(session), {
    cert, key, host: HOST, port: 0, ...versions, ...serverOptions,
  });
  const { via, ...rest } = clientOptions;
  const port = via ? (await via(endpoint.address.port)).port :
    endpoint.address.port;
  const client = connect(HOST, port, {
    rejectUnauthorized: false, ...versions, ...rest,
  });
  await client.opened;
  const server = await announced.promise;
  await server.opened;
  // Neither side's close is a failure.
  client.onerror = mustNotCall();
  server.onerror = mustNotCall();
  return { endpoint, client, server };
}

for (const versions of [V12, V13]) {
  const v = versions.maxVersion;

  // A server whose client goes quiet closes the session, though it keeps
  // writing to the client: what it sends is not activity. The client hears
  // the close_notify.
  {
    const idleTimeout = 400;
    const { endpoint, client, server } = await pair(versions, { idleTimeout });
    const start = performance.now();
    const retransmits = server.stats.retransmitCount;
    let received = 0;
    client.onmessage = () => received++;
    const writer = setInterval(() => server.send('tick'), 50);

    await server.closed;
    const elapsed = performance.now() - start;
    clearInterval(writer);
    assert.ok(elapsed >= idleTimeout - SLACK,
              `${v}: closed after ${elapsed}ms of ${idleTimeout}`);
    assert.ok(received > 0, `${v}: the server's writes arrived`);
    await client.closed;
    // Closing is what woke the timer, and it retransmitted nothing.
    assert.strictEqual(server.stats.retransmitCount, retransmits);
    await endpoint.close();
  }

  // A client that keeps sending keeps the session open well past the
  // timeout, and once it stops the server closes it a timeout later. Each
  // record moves the deadline without restarting the timer, which wakes at
  // the deadline it was set for and goes back to sleep for what remains;
  // none of those wakes is a retransmission.
  {
    const idleTimeout = 600;
    const { endpoint, client, server } = await pair(versions, { idleTimeout });
    const retransmits = server.stats.retransmitCount;
    let received = 0;
    let lastReceived;
    server.onmessage = () => {
      received++;
      lastReceived = performance.now();
    };
    const serverClosed = server.closed.then(() => performance.now());
    const sends = 24;
    for (let sent = 0; sent < sends; sent++) {
      client.send(`message ${sent}`);
      await new Promise((resolve) => setTimeout(resolve, 50));
    }

    const closedAt = await serverClosed;
    assert.strictEqual(received, sends,
                       `${v}: closed while the client was sending`);
    // Measured from the last message's arrival, not from a timer here that
    // could run late.
    const elapsed = closedAt - lastReceived;
    assert.ok(elapsed >= idleTimeout - SLACK,
              `${v}: closed ${elapsed}ms after the last message`);
    assert.strictEqual(server.stats.retransmitCount, retransmits);
    await client.closed;
    await endpoint.close();
  }

  // Datagrams from the client's address that do not authenticate are not
  // activity: a copy of a record the client sent, which the server drops as
  // a replay, and the same copy with a byte of its ciphertext changed, which
  // fails to decrypt. Both are put in front of the server throughout, and it
  // still closes on time.
  {
    const idleTimeout = 400;
    let captured;
    let proxy;
    const { endpoint, client, server } = await pair(versions, { idleTimeout }, {
      via: async (port) => {
        proxy = await relay(port, (msg) => { captured = msg; });
        return proxy;
      },
    });
    let received = 0;
    // The client's one message, captured on its way through.
    const arrived = Promise.withResolvers();
    server.onmessage = () => {
      received++;
      arrived.resolve();
    };
    client.send('only');
    await arrived.promise;
    const start = performance.now();
    const forged = Buffer.from(captured);
    forged[forged.length - 1] ^= 0xff;
    const injector = setInterval(() => {
      proxy.inject(captured);
      proxy.inject(forged);
    }, 25);

    await server.closed;
    const elapsed = performance.now() - start;
    clearInterval(injector);
    assert.ok(elapsed >= idleTimeout - SLACK,
              `${v}: closed after ${elapsed}ms of ${idleTimeout}`);
    // Delivered once, and the injected datagrams reached OpenSSL.
    assert.strictEqual(received, 1);
    assert.ok(server.stats.recordsRejected > 0n,
              `${v}: ${server.stats.recordsRejected} records rejected`);
    await client.closed;
    await endpoint.close();
    proxy.close();
  }

  // A client with the option closes a session whose server goes quiet, and
  // its endpoint with it; the server hears the close_notify.
  {
    const idleTimeout = 300;
    const { endpoint, client, server } =
      await pair(versions, {}, { idleTimeout });
    const start = performance.now();
    await client.closed;
    const elapsed = performance.now() - start;
    assert.ok(elapsed >= idleTimeout - SLACK,
              `${v}: closed after ${elapsed}ms of ${idleTimeout}`);
    await client.endpoint.closed;
    await server.closed;
    await endpoint.close();
  }
}

// Validation, for both entry points. 0 means no idle timeout.
for (const bad of [-1, 1.5, NaN]) {
  assert.throws(() => connect(HOST, 1, { idleTimeout: bad }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => listen(() => {}, {
    cert, key, host: HOST, port: 0, idleTimeout: bad,
  }), { code: 'ERR_OUT_OF_RANGE' });
}
for (const bad of ['100', null, 100n]) {
  assert.throws(() => connect(HOST, 1, { idleTimeout: bad }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => listen(() => {}, {
    cert, key, host: HOST, port: 0, idleTimeout: bad,
  }), { code: 'ERR_INVALID_ARG_TYPE' });
}
{
  const endpoint = listen(() => {}, {
    cert, key, host: HOST, port: 0, idleTimeout: 0,
  });
  await endpoint.close();
}

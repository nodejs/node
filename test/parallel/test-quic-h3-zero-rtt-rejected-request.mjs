// Flags: --experimental-quic --experimental-stream-iter --no-warnings

import { hasQuic, skip, mustCall, mustNotCall } from '../common/index.mjs';
import assert from 'node:assert';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');
const { bytes } = await import('stream/iter');

const alpn = 'h3';
const headers = {
  ':method': 'GET',
  ':path': '/',
  ':scheme': 'https',
  ':authority': 'localhost',
};

const onheaders = mustCall(function() {
  this.sendHeaders({ ':status': '200' });
  this.writer.writeSync('ok');
  this.writer.endSync();
}, 2);

async function request(session) {
  const stream = session.createBidirectionalStream({
    headers,
    onheaders: mustCall((received) => {
      assert.strictEqual(received[':status'], 200);
    }),
  });
  assert.strictEqual(new TextDecoder().decode(await bytes(stream)), 'ok');
  await stream.closed;
}

// Get a real ticket that the client can parse, so that it attempts early data.
// The servers below cannot decrypt it, so they reject the early data.
const gotTicket = Promise.withResolvers();
{
  const endpoint = await listen(mustCall(), { alpn: [alpn], onheaders });
  const session = await connect(endpoint.address, {
    alpn,
    onsessionticket: gotTicket.resolve,
  });
  await Promise.all([session.opened, gotTicket.promise]);
  await request(session);
  await session.close();
  await endpoint.close();
}
const sessionTicket = await gotTicket.promise;

// The HTTP/3 connection is restarted after the early data is rejected, so a new
// request on the same session succeeds.
{
  const endpoint = await listen(mustCall(), { alpn: [alpn], onheaders });
  const session = await connect(endpoint.address, {
    alpn,
    sessionTicket,
    onearlyrejected: mustCall(),
  });
  const stream = session.createBidirectionalStream({ headers });
  await assert.rejects(stream.closed, { code: 'ERR_QUIC_APPLICATION_ERROR' });

  const { earlyDataAttempted, earlyDataAccepted } = await session.opened;
  assert.strictEqual(earlyDataAttempted, true);
  assert.strictEqual(earlyDataAccepted, false);

  await request(session);
  await session.close();
  await endpoint.close();
}

// The server allows no unidirectional streams, so HTTP/3 cannot be restarted
// after the rejection. The session is closed with an error.
{
  const expected = { code: 'ERR_QUIC_TRANSPORT_ERROR' };
  const serverClosed = Promise.withResolvers();
  const endpoint = await listen(mustCall((serverSession) => {
    serverClosed.resolve(assert.rejects(serverSession.closed, expected));
  }), {
    alpn: [alpn],
    transportParams: { initialMaxStreamsUni: 0 },
    onheaders: mustNotCall(),
  });
  const session = await connect(endpoint.address, {
    alpn,
    sessionTicket,
    onearlyrejected: mustNotCall(),
    onerror: mustCall((err) => {
      assert.strictEqual(err.code, expected.code);
    }),
  });
  const stream = session.createBidirectionalStream({ headers });
  await Promise.all([
    assert.rejects(stream.closed, expected),
    assert.rejects(session.opened, expected),
    assert.rejects(session.closed, expected),
    serverClosed.promise,
  ]);
  await endpoint.close();
}

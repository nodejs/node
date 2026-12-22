// Flags: --experimental-quic --experimental-stream-iter --no-warnings

// Test: HTTP/3 error code handling.
// H3 application error codes are propagated correctly
// Graceful close uses H3_NO_ERROR - streams complete cleanly

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';
import * as fixtures from '../common/fixtures.mjs';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('node:quic');
const { createPrivateKey } = await import('node:crypto');
const { bytes } = await import('stream/iter');

const key = createPrivateKey(fixtures.readKey('agent1-key.pem'));
const cert = fixtures.readKey('agent1-cert.pem');
const decoder = new TextDecoder();

// Server closes with explicit application error code.
// Client's session closed rejects with the error.
{
  const serverDone = Promise.withResolvers();

  const serverEndpoint = await listen(mustCall(async (ss) => {
    ss.onstream = mustCall(async (stream) => {
      await stream.closed;
      // Close with an explicit H3 application error code.
      ss.close({ code: 0x101, type: 'application' });
      serverDone.resolve();
    });
  }), {
    alpn: ['h3'],
    sni: { '*': { keys: [key], certs: [cert] } },
    onheaders: mustCall(function(headers) {
      this.sendHeaders({ ':status': '200' });
      this.writer.writeSync('ok');
      this.writer.endSync();
    }),
  });

  const clientSession = await connect(serverEndpoint.address, {
    alpn: 'h3',
    servername: 'localhost',
    verifyPeer: 'manual',
  });
  await clientSession.opened;

  const stream = clientSession.createBidirectionalStream({
    headers: {
      ':method': 'GET',
      ':path': '/',
      ':scheme': 'https',
      ':authority': 'localhost',
    },
    onheaders: mustCall(function(headers) {
      assert.strictEqual(headers[':status'], 200);
    }),
  });

  const body = await bytes(stream);
  assert.strictEqual(decoder.decode(body), 'ok');
  await Promise.all([stream.closed, serverDone.promise]);

  // Client sees the application error code.
  await assert.rejects(clientSession.closed, {
    code: 'ERR_QUIC_APPLICATION_ERROR',
  });

  await serverEndpoint.close();
}

// Graceful close with no explicit error code.
// Both streams complete normally. The close uses H3_NO_ERROR
// which is treated as a clean shutdown (not an error).
{
  const serverDone = Promise.withResolvers();

  const serverEndpoint = await listen(mustCall(async (ss) => {
    ss.onstream = mustCall(async (stream) => {
      await stream.closed;
      ss.close();
      serverDone.resolve();
    });
  }), {
    alpn: ['h3'],
    sni: { '*': { keys: [key], certs: [cert] } },
    onheaders: mustCall(function(headers) {
      this.sendHeaders({ ':status': '200' });
      this.writer.writeSync('ok');
      this.writer.endSync();
    }),
  });

  const clientSession = await connect(serverEndpoint.address, {
    alpn: 'h3',
    servername: 'localhost',
    verifyPeer: 'manual',
  });
  await clientSession.opened;

  const stream = clientSession.createBidirectionalStream({
    headers: {
      ':method': 'GET',
      ':path': '/',
      ':scheme': 'https',
      ':authority': 'localhost',
    },
    onheaders: mustCall(function(headers) {
      assert.strictEqual(headers[':status'], 200);
    }),
  });

  const body = await bytes(stream);
  assert.strictEqual(decoder.decode(body), 'ok');
  await stream.closed;

  // Graceful close - session close promise resolves
  // because H3_NO_ERROR is a clean close.
  await serverDone.promise;
  await clientSession.close();
  await serverEndpoint.close();
}

// RESET_STREAM with H3_NO_ERROR is a clean application-level reset. It does
// not reject stream.closed, and truncatedReads: 'ignore' accepts the missing
// FIN without turning the nonzero code back into an error.
{
  const H3_NO_ERROR = 0x100n;
  const reset = Promise.withResolvers();

  const serverEndpoint = await listen(mustCall(), {
    alpn: ['h3'],
    sni: { '*': { keys: [key], certs: [cert] } },
    onheaders: mustCall(function() {
      this.resetStream(H3_NO_ERROR);
    }),
  });

  const clientSession = await connect(serverEndpoint.address, {
    alpn: 'h3',
    servername: 'localhost',
    verifyPeer: 'manual',
    truncatedReads: 'ignore',
  });
  await clientSession.opened;

  const stream = clientSession.createBidirectionalStream({
    headers: {
      ':method': 'GET',
      ':path': '/',
      ':scheme': 'https',
      ':authority': 'localhost',
    },
  });
  stream.onreset = mustCall((error) => {
    assert.strictEqual(error.code, 'ERR_QUIC_APPLICATION_ERROR');
    assert.strictEqual(error.errorCode, H3_NO_ERROR);
    reset.resolve();
  });
  stream.writer.endSync();

  const body = await bytes(stream);
  assert.strictEqual(body.byteLength, 0);
  await reset.promise;
  await stream.closed;

  await clientSession.close();
  await serverEndpoint.close();
}

// A locally sent STOP_SENDING with H3_NO_ERROR is a clean application-level
// truncation. With truncatedReads: 'ignore', the nonzero code does not fail
// the read.
{
  const H3_NO_ERROR = 0x100n;

  const serverEndpoint = await listen(mustCall(), {
    alpn: ['h3'],
    sni: { '*': { keys: [key], certs: [cert] } },
    onheaders: mustCall(),
  });

  const clientSession = await connect(serverEndpoint.address, {
    alpn: 'h3',
    servername: 'localhost',
    verifyPeer: 'manual',
    truncatedReads: 'ignore',
  });
  await clientSession.opened;

  const stream = clientSession.createBidirectionalStream({
    headers: {
      ':method': 'GET',
      ':path': '/',
      ':scheme': 'https',
      ':authority': 'localhost',
    },
  });
  stream.writer.endSync();

  stream.stopSending(H3_NO_ERROR);
  const body = await bytes(stream);
  assert.strictEqual(body.byteLength, 0);
  await stream.closed;

  await clientSession.close();
  await serverEndpoint.close();
}

{
  const H3_FRAME_UNEXPECTED = 0x105n;
  const expected = {
    code: 'ERR_QUIC_APPLICATION_ERROR',
    errorCode: H3_FRAME_UNEXPECTED,
  };
  const serverDone = Promise.withResolvers();

  const serverEndpoint = await listen(mustCall(async (ss) => {
    await assert.rejects(ss.closed, expected);
    serverDone.resolve();
  }), {
    alpn: ['h3'],
    sni: { '*': { keys: [key], certs: [cert] } },
    onheaders: mustCall(function() {
      this.closed.catch(() => {});
      this.sendHeaders({ ':status': '200' });
      this.sendTrailers({ 'x-trailer': 'value' });
      this.sendInformationalHeaders({ ':status': '103' });
      this.writer.endSync();
    }),
  });

  const clientSession = await connect(serverEndpoint.address, {
    alpn: 'h3',
    servername: 'localhost',
    verifyPeer: 'manual',
  });
  await clientSession.opened;

  const stream = clientSession.createBidirectionalStream({
    headers: {
      ':method': 'GET',
      ':path': '/',
      ':scheme': 'https',
      ':authority': 'localhost',
    },
  });

  await assert.rejects(stream.closed, expected);
  await assert.rejects(clientSession.closed, expected);
  await serverDone.promise;

  await serverEndpoint.close();
}

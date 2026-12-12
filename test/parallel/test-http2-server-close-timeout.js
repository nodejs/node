'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const { once } = require('events');
const http2 = require('http2');
const https = require('https');
const net = require('net');
const { text } = require('stream/consumers');
const { setTimeout: delay } = require('timers/promises');
const { Worker, parentPort, workerData } = require('worker_threads');
const fixtures = require('../common/fixtures');

if (workerData?.url) {
  const client = http2.connect(workerData.url, { rejectUnauthorized: false });
  const req = client.request();
  req.on('response', () => {
    // Keep the transport open without processing the peer's shutdown.
    parentPort.postMessage('response');
    Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0);
  });
  return;
}

async function startServer(secure, allowHTTP1 = false) {
  const server = secure ? http2.createSecureServer({
    key: fixtures.readKey('agent1-key.pem'),
    cert: fixtures.readKey('agent1-cert.pem'),
    allowHTTP1,
  }) : http2.createServer();
  server.listen(0);
  await once(server, 'listening');
  const url = `http${secure ? 's' : ''}://localhost:${server.address().port}`;
  return { server, url };
}

async function openStream(secure) {
  const { server, url } = await startServer(secure);
  const active = once(server, 'stream');
  const client = http2.connect(url, { rejectUnauthorized: false });
  const req = client.request();
  const [stream] = await active;
  return { server, client, req, stream };
}

async function validatesOptions(secure) {
  const { server } = await startServer(secure);
  for (const timeout of [0, -1, 1.5, 2 ** 31, NaN, Infinity]) {
    assert.throws(() => server.close({ timeout }), { code: 'ERR_OUT_OF_RANGE' });
  }
  for (const timeout of ['1', null, true, {}, 1n]) {
    assert.throws(() => server.close({ timeout }), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.strictEqual(server.listening, true);
  await new Promise((resolve) => server.close(common.mustSucceed(resolve)));
}

async function completesBeforeDeadline(secure) {
  const { server, client, req, stream } = await openStream(secure);
  const goaway = once(client, 'goaway');
  const closed = once(server, 'close');
  server.close({ timeout: common.platformTimeout(60_000) }, common.mustSucceed());
  await goaway;
  stream.end('complete');
  assert.strictEqual(await text(req), 'complete');
  assert.strictEqual(req.rstCode, http2.constants.NGHTTP2_NO_ERROR);
  await closed;
}

async function clearsDeadlineOnClose(secure) {
  const { server } = await startServer(secure);
  const closeListeners = server.listenerCount('close');
  const listeningListeners = server.listenerCount('listening');
  const closed = once(server, 'close');
  server.close({ timeout: 60_000 });
  const kCloseTimeout = Object.getOwnPropertySymbols(server)
    .find((symbol) => symbol.description === 'closeTimeout');
  const timer = server[kCloseTimeout];
  assert.strictEqual(timer._destroyed, false);
  await closed;
  assert.strictEqual(timer._destroyed, true);
  assert.strictEqual(server.listenerCount('close'), closeListeners);
  assert.strictEqual(server.listenerCount('listening'), listeningListeners);
}

async function closesPausedClient(secure, finishStream) {
  const { server, url } = await startServer(secure);
  const active = once(server, 'stream');
  const worker = new Worker(__filename, { workerData: { url } });
  try {
    const ready = once(worker, 'message');
    const [stream] = await active;
    stream.respond();
    await ready;
    if (finishStream) {
      // Even after the session drains, its socket can outlive the deadline.
      const finished = once(stream, 'close');
      stream.end();
      await finished;
    }
    const closed = once(server, 'close');
    server.close({ timeout: common.platformTimeout(50) }, common.mustSucceed());
    await closed;
    assert.strictEqual(stream.destroyed, true);
  } finally {
    await worker.terminate();
  }
}

async function closesHttp1Fallback() {
  const { server, url } = await startServer(true, true);
  const request = once(server, 'request');
  const client = https.get(url, { rejectUnauthorized: false }, common.mustNotCall());
  const error = once(client, 'error');
  const [req] = await request;
  assert.strictEqual(req.httpVersion, '1.1');
  const closed = once(server, 'close');
  server.close({ timeout: common.platformTimeout(50) }, common.mustSucceed());
  await closed;
  const [err] = await error;
  assert.strictEqual(err.code, 'ECONNRESET');
}

async function earliestDeadlineWins(secure, first, second) {
  const { server, req, stream } = await openStream(secure);
  req.resume();
  const closed = once(server, 'close');
  server.close({ timeout: first });
  server.close({ timeout: second });
  await closed;
  assert.strictEqual(stream.destroyed, true);
}

async function relistenCancelsDeadline(secure, waitForListening) {
  const { server, req, stream } = await openStream(secure);
  stream.respond();
  const closed = once(server, 'close');
  const timeout = common.platformTimeout(50);
  server.close({ timeout });
  server.listen(0);
  assert.strictEqual(server.listening, true);
  if (waitForListening) {
    await once(server, 'listening');
  } else {
    server.close();
  }
  await delay(2 * timeout);
  assert.strictEqual(stream.destroyed, false);
  if (waitForListening)
    server.close();
  stream.end('complete');
  assert.strictEqual(await text(req), 'complete');
  await closed;
}

async function closeInListeningHandlerKeepsNewDeadline(secure) {
  const { server, req, stream } = await openStream(secure);
  req.resume();
  const closed = once(server, 'close');
  server.close({ timeout: common.platformTimeout(60_000) });
  server.prependOnceListener('listening', common.mustCall(() => {
    server.close({ timeout: common.platformTimeout(50) }, common.mustSucceed());
  }));
  server.listen(0);
  await closed;
  assert.strictEqual(stream.destroyed, true);
}

async function failedRelistenKeepsDeadline(secure) {
  const occupied = net.createServer().listen(0);
  await once(occupied, 'listening');
  const { server, req, stream } = await openStream(secure);
  req.resume();
  const closed = Promise.withResolvers();
  server.close({ timeout: common.platformTimeout(50) }, common.mustSucceed(closed.resolve));
  const error = once(server, 'error');
  server.listen(occupied.address().port);
  const [err] = await error;
  assert.strictEqual(err.code, 'EADDRINUSE');
  occupied.close();
  await closed.promise;
  assert.strictEqual(stream.destroyed, true);
}

(async () => {
  const short = common.platformTimeout(50);
  const long = 2 ** 31 - 1;
  for (const secure of [false, true]) {
    await validatesOptions(secure);
    await completesBeforeDeadline(secure);
    await clearsDeadlineOnClose(secure);
    await closesPausedClient(secure, false);
    await closesPausedClient(secure, true);
    await earliestDeadlineWins(secure, short, long);
    await earliestDeadlineWins(secure, long, short);
    await relistenCancelsDeadline(secure, false);
    await relistenCancelsDeadline(secure, true);
    await closeInListeningHandlerKeepsNewDeadline(secure);
    await failedRelistenKeepsDeadline(secure);
  }
  await closesHttp1Fallback();
})().then(common.mustCall());

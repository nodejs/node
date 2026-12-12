'use strict';

const common = require('../common');
const assert = require('assert');
const { once } = require('events');
const { createServer, get } = require('http');
const net = require('net');
const { text } = require('stream/consumers');

function listen(server) {
  return new Promise((resolve) => server.listen(0, resolve));
}

// Active connections are closed when the timeout expires.
async function closesActiveConnections() {
  const server = createServer(common.mustCall((req, res) => {
    // Never send a response.
    res.on('close', common.mustCall());
    const ret = server.close({ timeout: common.platformTimeout(100) },
                             common.mustSucceed());
    assert.strictEqual(ret, server);
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  get({ port: server.address().port }, common.mustNotCall())
    .on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ECONNRESET');
    }));

  await promise;
}

// Requests that end before the timeout are not interrupted.
async function doesNotInterruptRequests() {
  const server = createServer(common.mustCall((req, res) => {
    server.close({ timeout: common.platformTimeout(60_000) },
                 common.mustSucceed());
    setTimeout(() => res.end('ok'), common.platformTimeout(50));
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  get({
    port: server.address().port,
    headers: { connection: 'close' },
  }, common.mustCall((res) => {
    let body = '';
    res.setEncoding('utf8');
    res.on('data', (chunk) => { body += chunk; });
    res.on('end', common.mustCall(() => {
      assert.strictEqual(body, 'ok');
    }));
  }));

  await promise;
}

// An upgraded socket keeps the server open past the timeout. Calling close()
// again does not leak 'close' listeners.
async function closeAgainAfterTimeout() {
  const server = createServer(common.mustNotCall());

  server.on('upgrade', common.mustCall((req, socket) => {
    const baseline = server.listenerCount('close');
    server.close({ timeout: common.platformTimeout(10) });
    assert.strictEqual(server.listenerCount('close'), baseline + 1);

    setTimeout(common.mustCall(() => {
      assert.strictEqual(server.listening, false);
      assert.strictEqual(server.listenerCount('close'), baseline);

      server.close({ timeout: common.platformTimeout(60_000) });
      assert.strictEqual(server.listenerCount('close'), baseline + 1);

      server.once('close', common.mustCall(() => {
        assert.strictEqual(server.listenerCount('close'), baseline);
      }));
      socket.destroy();
    }), common.platformTimeout(50));
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  const client = net.connect(server.address().port, common.mustCall(() => {
    client.write('GET / HTTP/1.1\r\n' +
                 'Host: localhost\r\n' +
                 'Connection: Upgrade\r\n' +
                 'Upgrade: test\r\n\r\n');
  }));
  client.resume();
  client.on('close', common.mustCall());

  await promise;
}

// When close() is called more than once, the earliest deadline wins.
async function earliestTimeoutWins(first, second) {
  const server = createServer(common.mustCall((req, res) => {
    // Never send a response.
    res.on('close', common.mustCall());
    const baseline = server.listenerCount('close');
    server.close({ timeout: first });
    server.close({ timeout: second });
    assert.strictEqual(server.listenerCount('close'), baseline + 1);
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  get({ port: server.address().port }, common.mustNotCall())
    .on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ECONNRESET');
    }));

  await promise;
}

// Listening again cancels the timeout.
async function listenAgainCancelsTimeout() {
  const server = createServer(common.mustCall((req, res) => {
    const baseline = server.listenerCount('close');
    server.close({ timeout: common.platformTimeout(10) });
    assert.strictEqual(server.listenerCount('close'), baseline + 1);

    server.listen(0, common.mustCall(() => {
      assert.strictEqual(server.listenerCount('close'), baseline);

      // Close first, or closeIdleConnections() destroys the socket.
      setTimeout(common.mustCall(() => {
        server.close();
        res.end('ok');
      }), common.platformTimeout(50));
    }));
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  get({
    port: server.address().port,
    headers: { connection: 'close' },
  }, common.mustCall((res) => {
    res.resume();
    res.on('end', common.mustCall());
  }));

  await promise;
}

async function closeBeforeListeningEventCancelsTimeout() {
  const timeout = common.platformTimeout(10);
  const server = createServer(common.mustCall((req, res) => {
    server.close({ timeout });
    server.listen(0);
    assert.strictEqual(server.listening, true);
    server.close();

    // Keep the response open past the original deadline.
    setTimeout(() => res.end('ok'), timeout * 2);
  }));

  await listen(server);
  const client = get({ port: server.address().port, agent: false });
  const [res] = await once(client, 'response');
  assert.strictEqual(await text(res), 'ok');
}

async function closeInListeningHandlerKeepsNewTimeout() {
  const timeout = common.platformTimeout(10);
  const server = createServer(common.mustCall((req, res) => {
    server.close({ timeout: common.platformTimeout(60_000) });
    server.prependOnceListener('listening', common.mustCall(() => {
      server.close({ timeout }, common.mustSucceed());
      setTimeout(() => res.end('too late'), timeout * 2);
    }));
    server.listen(0);
  }));
  await listen(server);
  const closed = once(server, 'close');
  get({ port: server.address().port }, common.mustNotCall())
    .on('error', common.expectsError({ code: 'ECONNRESET' }));
  await closed;
}

async function failedListenKeepsTimeout() {
  const occupied = net.createServer();
  await listen(occupied);
  const closed = Promise.withResolvers();
  const server = createServer(common.mustCall(() => {
    server.close({ timeout: common.platformTimeout(50) }, common.mustSucceed(closed.resolve));
    server.once('error', common.expectsError({ code: 'EADDRINUSE' }));
    server.listen(occupied.address().port);
  }));
  await listen(server);
  get({ port: server.address().port }, common.mustNotCall())
    .on('error', common.expectsError({ code: 'ECONNRESET' }));
  await closed.promise;
  occupied.close();
}

// Options are validated before the server stops listening.
async function validatesOptions() {
  const server = createServer(common.mustNotCall());

  await listen(server);

  for (const timeout of [0, -1, 1.5, 2 ** 31, NaN, Infinity]) {
    assert.throws(() => server.close({ timeout }), {
      code: 'ERR_OUT_OF_RANGE',
      name: 'RangeError',
    });
  }

  for (const timeout of ['1', null, true, {}, 1n]) {
    assert.throws(() => server.close({ timeout }), {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError',
    });
  }

  assert.strictEqual(server.listening, true);

  // Other first arguments are ignored.
  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);
  server.close('SIGTERM');

  await promise;
}

(async () => {
  await closesActiveConnections();
  await doesNotInterruptRequests();
  await closeAgainAfterTimeout();
  await earliestTimeoutWins(common.platformTimeout(100),
                            common.platformTimeout(60_000));
  await earliestTimeoutWins(common.platformTimeout(60_000),
                            common.platformTimeout(100));
  await listenAgainCancelsTimeout();
  await closeBeforeListeningEventCancelsTimeout();
  await closeInListeningHandlerKeepsNewTimeout();
  await failedListenKeepsTimeout();
  await validatesOptions();
})().then(common.mustCall());

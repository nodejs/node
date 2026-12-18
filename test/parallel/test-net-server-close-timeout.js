'use strict';

const common = require('../common');
const assert = require('assert');
const net = require('net');

function listen(server) {
  return new Promise((resolve) => server.listen(0, resolve));
}

function connect(server) {
  const client = net.connect(server.address().port);
  client.resume();
  return client;
}

// Open connections are destroyed when the timeout expires.
async function closesOpenConnections() {
  const server = net.createServer(common.mustCall((socket) => {
    socket.on('close', common.mustCall());
    const ret = server.close({ timeout: common.platformTimeout(100) },
                             common.mustSucceed());
    assert.strictEqual(ret, server);
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  connect(server).on('close', common.mustCall());

  await promise;
}

// Connections that end before the timeout are not interrupted.
async function doesNotInterruptConnections() {
  const server = net.createServer(common.mustCall((socket) => {
    server.close({ timeout: common.platformTimeout(60_000) },
                 common.mustSucceed());
    setTimeout(() => socket.end('ok'), common.platformTimeout(50));
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  let body = '';
  const client = net.connect(server.address().port);
  client.setEncoding('utf8');
  client.on('data', (chunk) => { body += chunk; });
  client.on('end', common.mustCall(() => {
    assert.strictEqual(body, 'ok');
  }));

  await promise;
}

// When close() is called more than once, the earliest deadline wins.
async function earliestTimeoutWins(first, second) {
  const server = net.createServer(common.mustCall((socket) => {
    socket.on('close', common.mustCall());
    const baseline = server.listenerCount('close');
    server.close({ timeout: first });
    server.close({ timeout: second });
    assert.strictEqual(server.listenerCount('close'), baseline + 1);

    server.once('close', common.mustCall(() => {
      assert.strictEqual(server.listenerCount('close'), baseline);
    }));
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  connect(server).on('close', common.mustCall());

  await promise;
}

// Listening again cancels the timeout.
async function listenAgainCancelsTimeout() {
  const server = net.createServer(common.mustCall((socket) => {
    const baseline = server.listenerCount('close');
    server.close({ timeout: common.platformTimeout(10) });
    assert.strictEqual(server.listenerCount('close'), baseline + 1);

    server.listen(0, common.mustCall(() => {
      assert.strictEqual(server.listenerCount('close'), baseline);

      setTimeout(common.mustCall(() => {
        assert.strictEqual(socket.destroyed, false);
        server.close();
        socket.end('ok');
      }), common.platformTimeout(50));
    }));
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  let body = '';
  const client = net.connect(server.address().port);
  client.setEncoding('utf8');
  client.on('data', (chunk) => { body += chunk; });
  client.on('end', common.mustCall(() => {
    assert.strictEqual(body, 'ok');
  }));

  await promise;
}

// Closing again after listening again, before 'listening' is emitted, cancels
// the timeout.
async function closeBeforeListeningCancelsTimeout() {
  const server = net.createServer(common.mustCall((socket) => {
    const baseline = server.listenerCount('close');
    server.close({ timeout: common.platformTimeout(10) });
    assert.strictEqual(server.listenerCount('close'), baseline + 1);

    server.listen(0);
    assert.strictEqual(server.listening, true);
    server.close();
    assert.strictEqual(server.listenerCount('close'), baseline);

    setTimeout(common.mustCall(() => {
      assert.strictEqual(socket.destroyed, false);
      socket.end('ok');
    }), common.platformTimeout(50));
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  let body = '';
  const client = net.connect(server.address().port);
  client.setEncoding('utf8');
  client.on('data', (chunk) => { body += chunk; });
  client.on('end', common.mustCall(() => {
    assert.strictEqual(body, 'ok');
  }));

  await promise;
}

// A timeout passed when closing again after listening again replaces the
// previous one.
async function closeAfterRelistenUsesNewTimeout() {
  const server = net.createServer(common.mustCall((socket) => {
    socket.on('close', common.mustCall());
    const baseline = server.listenerCount('close');
    server.close({ timeout: common.platformTimeout(60_000) });

    server.listen(0);
    server.close({ timeout: common.platformTimeout(100) });
    assert.strictEqual(server.listenerCount('close'), baseline + 1);
  }));

  await listen(server);

  const { promise, resolve } = Promise.withResolvers();
  server.on('close', resolve);

  const client = connect(server);
  client.on('close', common.mustCall());

  await promise;
}

// Options are validated before the server stops listening.
async function validatesOptions() {
  const server = net.createServer(common.mustNotCall());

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

// The callback still reports a server that is not running.
async function notRunning() {
  const server = net.createServer(common.mustNotCall());

  const { promise, resolve } = Promise.withResolvers();
  server.close({ timeout: common.platformTimeout(100) },
               common.mustCall((err) => {
                 assert.strictEqual(err.code, 'ERR_SERVER_NOT_RUNNING');
                 resolve();
               }));

  await promise;
}

(async () => {
  await closesOpenConnections();
  await doesNotInterruptConnections();
  await earliestTimeoutWins(common.platformTimeout(100),
                            common.platformTimeout(60_000));
  await earliestTimeoutWins(common.platformTimeout(60_000),
                            common.platformTimeout(100));
  await listenAgainCancelsTimeout();
  await closeBeforeListeningCancelsTimeout();
  await closeAfterRelistenUsesNewTimeout();
  await validatesOptions();
  await notRunning();
})().then(common.mustCall());

'use strict';
const common = require('../common');
const assert = require('assert');
const { getEventListeners } = require('events');
const net = require('net');

{
  // Test bad signal.
  const server = net.createServer();
  assert.throws(
    () => server.listen({ port: 0, signal: 'INVALID_SIGNAL' }),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError'
    });
}

{
  // Test close.
  const server = net.createServer();
  const controller = new AbortController();
  server.on('close', common.mustCall());
  server.listen({ port: 0, signal: controller.signal });
  controller.abort();
}

{
  // Test close with pre-aborted signal.
  const server = net.createServer();
  const signal = AbortSignal.abort();
  server.on('close', common.mustCall());
  server.listen({ port: 0, signal });
}

{
  // A failed host lookup must detach the signal before emitting 'error'.
  const dns = require('dns');
  const { lookup } = dns;
  const lookupError = new Error('lookup failed');
  dns.lookup = common.mustCall((host, options, callback) => {
    dns.lookup = lookup;
    process.nextTick(callback, lookupError);
  });
  const { signal } = new AbortController();
  const server = net.createServer();
  server.once('error', common.mustCall((err) => {
    assert.strictEqual(err, lookupError);
    assert.strictEqual(getEventListeners(signal, 'abort').length, 0);
  }));
  server.listen({ port: 0, host: 'example.test', signal });
}

{
  // A signal passed to a listen() call that fails asynchronously is detached
  // from the server, so it does not close a later listener.
  const blocker = net.createServer();
  blocker.listen(0, common.mustCall(() => {
    const server = net.createServer();
    const controller = new AbortController();
    server.once('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'EADDRINUSE');
      assert.strictEqual(
        getEventListeners(controller.signal, 'abort').length, 0);
      blocker.close();

      server.listen(0, common.mustCall(() => {
        controller.abort();
        assert.strictEqual(server.listening, true);
        server.close();
      }));
    }));
    server.listen({
      port: blocker.address().port,
      signal: controller.signal,
    });
  }));
}

{
  // Aborting the signal after a failed listen() call does not emit 'close'.
  const blocker = net.createServer();
  blocker.listen(0, common.mustCall(() => {
    const server = net.createServer();
    const controller = new AbortController();
    server.on('close', common.mustNotCall());
    server.once('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'EADDRINUSE');
      blocker.close();
      controller.abort();
    }));
    server.listen({
      port: blocker.address().port,
      signal: controller.signal,
    });
  }));
}

{
  // A signal passed to a listen() call that throws does not close a later
  // listener.
  const server = net.createServer();
  const controller = new AbortController();
  assert.throws(
    () => server.listen({ port: -1, signal: controller.signal }),
    { code: 'ERR_SOCKET_BAD_PORT' });

  server.listen(0, common.mustCall(() => {
    assert.strictEqual(
      getEventListeners(controller.signal, 'abort').length, 0);
    controller.abort();
    assert.strictEqual(server.listening, true);
    server.close();
  }));
}

{
  // The error from a previous attempt must not detach the current signal.
  const blocker = net.createServer();
  blocker.listen(0, common.mustCall(() => {
    const server = net.createServer();
    const controller = new AbortController();
    server.once('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'EADDRINUSE');
      // The retry is still waiting for its host lookup.
      assert.throws(() => server.listen(0), { code: 'ERR_SERVER_ALREADY_LISTEN' });
    }));
    server.listen(blocker.address().port);
    server.close();
    server.listen({
      port: 0,
      host: '127.0.0.1',
      signal: controller.signal,
    }, common.mustCall(() => {
      controller.abort();
      assert.strictEqual(server.listening, false);
      blocker.close();
    }));
  }));
}

{
  // A synchronous failure must detach the signal even without a retry.
  const server = net.createServer();
  const controller = new AbortController();
  server.on('close', common.mustNotCall());
  assert.throws(
    () => server.listen({ port: -1, signal: controller.signal }),
    { code: 'ERR_SOCKET_BAD_PORT' });
  assert.strictEqual(getEventListeners(controller.signal, 'abort').length, 0);
  controller.abort();

  assert.throws(
    () => server.listen({ port: -1, signal: AbortSignal.abort() }),
    { code: 'ERR_SOCKET_BAD_PORT' });
}

{
  // A pre-aborted signal must not close a retry on the next tick.
  const server = net.createServer();
  assert.throws(
    () => server.listen({ port: -1, signal: AbortSignal.abort() }),
    { code: 'ERR_SOCKET_BAD_PORT' });
  server.listen(0, common.mustCall(() => server.close()));
}

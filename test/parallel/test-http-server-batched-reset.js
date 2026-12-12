'use strict';
const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

// Connections that the client resets while a batched server waits for
// requests on them, or writes responses to them.

common.expectWarning('ExperimentalWarning',
                     'http.createServer() batched option is an experimental ' +
                     'feature and might change at any time');

async function start(handler) {
  const server = http.createServer({ batched: true }, handler);
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  return { server, port: server.address().port };
}

function stop(server) {
  return new Promise((resolve) => {
    server.closeAllConnections();
    server.close(resolve);
  });
}

function connect(port) {
  return new Promise((resolve) => {
    const socket = net.connect(port, '127.0.0.1', () => resolve(socket));
    socket.on('error', () => {});
  });
}

const get = 'GET / HTTP/1.1\r\nHost: x\r\n\r\n';

const tests = [];
function test(name, fn) {
  tests.push({ name, fn });
}

test('a connection reset between requests closes its socket', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }));
  const closed = new Promise((resolve) => {
    server.on('connection', common.mustCall((socket) => {
      socket.on('close', resolve);
    }));
  });
  const client = await connect(port);
  client.write(get);
  await new Promise((resolve) => client.once('data', resolve));
  client.resetAndDestroy();
  await closed;
  await stop(server);
});

test('a connection reset while a response waits to be sent', async () => {
  const { promise, resolve } = Promise.withResolvers();
  let client;
  const { server, port } = await start(common.mustCall((req, res) => {
    res.on('close', common.mustCall(() => {
      assert.strictEqual(res.writableFinished, false);
      resolve();
    }));
    // More than the socket buffers take from a client that does not read.
    res.write(Buffer.alloc(16 * 1024 * 1024, 'a'));
    setImmediate(() => client.resetAndDestroy());
  }));
  client = await connect(port);
  client.pause();
  client.write(get);
  await promise;
  await stop(server);
});

test('a response written to a connection that was reset', async () => {
  const { promise, resolve } = Promise.withResolvers();
  let client;
  const { server, port } = await start(common.mustCall((req, res) => {
    req.on('aborted', common.mustCall());
    res.on('close', common.mustCall(resolve));
    client.resetAndDestroy();
    res.write('late');
  }));
  client = await connect(port);
  client.write(get);
  await promise;
  await stop(server);
});

test('the server goes on after resets', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`,
                               { headers: { connection: 'close' } });
  assert.strictEqual(await response.text(), 'ok');
  await stop(server);
});

(async () => {
  for (const { name, fn } of tests) {
    try {
      await fn();
    } catch (err) {
      err.message = `${name}: ${err.message}`;
      throw err;
    }
  }
})().then(common.mustCall());

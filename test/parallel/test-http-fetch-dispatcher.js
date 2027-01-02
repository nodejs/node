'use strict';

const common = require('../common');
const assert = require('assert');
const http = require('http');
const { once } = require('events');
const { test } = require('node:test');

async function startServer(t) {
  const server = http.createServer((req, res) => {
    // Keep requests pending for some time
    setTimeout(() => res.end(`${req.socket.remotePort}`), 20);
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  t.after(() => server.close());
  return { server, port: server.address().port };
}

async function getText(...args) {
  const res = await fetch(...args);
  return res.text();
}

test('the global dispatcher is a FetchAgent by default', () => {
  const dispatcher = http.getGlobalDispatcher();
  assert.ok(dispatcher instanceof http.FetchAgent);
  assert.strictEqual(http.getGlobalDispatcher(), dispatcher);
});

test('the exports are available as named ESM exports', async () => {
  const ns = await import('node:http');
  for (const name of ['FetchAgent', 'FetchProxyAgent',
                      'getGlobalDispatcher', 'setGlobalDispatcher']) {
    assert.strictEqual(typeof http[name], 'function');
    assert.strictEqual(ns[name], http[name]);
  }
});

test('a FetchAgent can be used for a single request', async (t) => {
  const { port } = await startServer(t);
  const lookup = common.mustCall((hostname, options, callback) => {
    assert.strictEqual(hostname, 'example.test');
    callback(null, [{ address: '127.0.0.1', family: 4 }]);
  });
  const dispatcher = new http.FetchAgent({ connections: 1, connect: { lookup } });
  const url = `http://example.test:${port}`;

  const ports = await Promise.all([
    getText(url, { dispatcher }),
    getText(url, { dispatcher }),
    getText(url, { dispatcher }),
  ]);
  assert.strictEqual(new Set(ports).size, 1);

  await dispatcher.close();
  await assert.rejects(fetch(url, { dispatcher }), TypeError);
});

test('the global dispatcher can be replaced and restored', async (t) => {
  const { server, port } = await startServer(t);
  const url = `http://127.0.0.1:${port}`;
  const previous = http.getGlobalDispatcher();
  const dispatcher = new http.FetchAgent({ connections: 1 });
  t.after(() => http.setGlobalDispatcher(previous));

  http.setGlobalDispatcher(dispatcher);
  assert.strictEqual(http.getGlobalDispatcher(), dispatcher);
  const ports = await Promise.all([getText(url), getText(url), getText(url)]);
  assert.strictEqual(new Set(ports).size, 1);

  await dispatcher.close();
  await assert.rejects(fetch(url), TypeError);

  // http.request() does not use the dispatcher.
  const req = http.get(url, { agent: false });
  const [res] = await once(req, 'response');
  res.resume();
  await once(res, 'end');

  http.setGlobalDispatcher(previous);
  assert.match(await getText(url), /^\d+$/);
  server.closeAllConnections();
});

test('setGlobalDispatcher() validates the dispatcher', () => {
  const previous = http.getGlobalDispatcher();
  for (const value of [undefined, null, 1, 'http://localhost', () => {}, {},
                       { dispatch: true }, new http.Agent()]) {
    assert.throws(() => http.setGlobalDispatcher(value), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
  }
  assert.strictEqual(http.getGlobalDispatcher(), previous);
});

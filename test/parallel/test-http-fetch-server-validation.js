// Flags: --experimental-http-serve --no-warnings
'use strict';

// Argument type validation across the Fetch Server API. Object-typed
// arguments accept any ECMAScript Object, including functions and arrays,
// and reject other values with ERR_INVALID_ARG_TYPE.

const common = require('../common');
if (!common.hasHttpServe) common.skip('missing Fetch Server API');
if (!common.hasCrypto) common.skip('missing crypto');

const assert = require('assert');
const http = require('http');
const net = require('net');
const { once } = require('events');
const { test } = require('node:test');
const { serve, ServerResponse } = http.fetchServer;

const kNonObjects = [0, 1n, 'x', true, Symbol('s')];

function invalidObject(name, value) {
  return {
    code: 'ERR_INVALID_ARG_TYPE',
    name: 'TypeError',
    message: `The "${name}" argument must be of type object.` +
             common.invalidArgTypeHelper(value),
  };
}

function invalidHeadersInit(name, value) {
  return {
    code: 'ERR_INVALID_ARG_TYPE',
    name: 'TypeError',
    message: `The "${name}" argument must be an instance of Array or Object.` +
             common.invalidArgTypeHelper(value),
  };
}

async function text(iterable) {
  const chunks = [];
  for await (const batch of iterable) chunks.push(...batch);
  return Buffer.concat(chunks).toString();
}

test('serve() handler', async () => {
  for (const value of [null, undefined, ...kNonObjects]) {
    assert.throws(() => serve(value), invalidObject('handler', value));
  }
  // A function with a fetch method is a valid handler.
  const handler = Object.assign(function() {}, {
    fetch() { return new ServerResponse(); },
  });
  const server = serve(handler, { port: 0, hostname: '127.0.0.1' });
  await server.ready;
  await server.close();
});

test('serve() options and nested dictionaries', async () => {
  const handler = { fetch() { return new ServerResponse(); } };
  for (const value of kNonObjects) {
    assert.throws(() => serve(handler, value), invalidObject('options', value));
    for (const name of ['limits', 'timeouts', 'tls']) {
      assert.throws(() => serve(handler, { port: 0, [name]: value }),
                    invalidObject(name, value));
    }
  }
  // Nullish nested dictionaries are treated as absent.
  const server = serve(handler, {
    port: 0, hostname: '127.0.0.1', limits: null, timeouts: undefined,
    tls: null,
  });
  await server.ready;
  await server.close();
});

test('server.listen() options', async () => {
  const server = serve({ fetch() { return new ServerResponse(); } });
  try {
    for (const value of kNonObjects) {
      await assert.rejects(server.listen(value), invalidObject('options', value));
    }
    await server.listen(null);
    await server.listen(Object.assign(() => {}, { port: 0,
                                                  hostname: '127.0.0.1' }));
  } finally {
    await server.close();
  }
});

test('ServerResponse init and headers', async () => {
  for (const value of kNonObjects) {
    assert.throws(() => new ServerResponse(null, value),
                  invalidObject('init', value));
    assert.throws(() => ServerResponse.json({}, value),
                  invalidObject('init', value));
    assert.throws(() => new ServerResponse(null, { headers: value }),
                  invalidHeadersInit('headers', value));
  }
  assert.strictEqual(new ServerResponse(null, null).status, 200);
  const init = Object.assign(() => {}, { status: 201 });
  assert.strictEqual(new ServerResponse(null, init).status, 201);

  for (const pair of [null, 5, 'ab']) {
    assert.throws(() => new ServerResponse(null, { headers: [pair] }), {
      code: 'ERR_INVALID_ARG_VALUE',
      name: 'TypeError',
    });
  }
  // A function with an iterator is a valid sequence of pairs.
  const pairs = Object.assign(() => {}, {
    *[Symbol.iterator]() { yield ['x-a', '1']; },
  });
  const response = new ServerResponse(null, { headers: pairs });
  assert.strictEqual(response.headers.get('x-a'), '1');

  const failing = new ServerResponse(null, { trailers: Promise.resolve(5) });
  await assert.rejects(failing.trailers, invalidHeadersInit('trailers', 5));
});

test('header names and values', () => {
  const invalidName = { code: 'ERR_INVALID_HTTP_TOKEN', name: 'TypeError' };
  const invalidValue = { code: 'ERR_INVALID_CHAR', name: 'TypeError' };
  const headers = new ServerResponse().headers;
  for (const name of ['', 'a b', 'a:b', 'caf\u00e9']) {
    assert.throws(() => headers.get(name), invalidName);
    assert.throws(() => headers.has(name), invalidName);
    assert.throws(() => headers.delete(name), invalidName);
    assert.throws(() => headers.set(name, 'x'), invalidName);
    assert.throws(() => headers.append(name, 'x'), invalidName);
    assert.throws(() => new ServerResponse(null, { headers: { [name]: 'x' } }),
                  invalidName);
    assert.throws(() => new ServerResponse(null, { headers: [[name, 'x']] }),
                  invalidName);
  }
  for (const value of ['a\0b', 'a\nb', 'a\rb']) {
    assert.throws(() => headers.set('x', value), invalidValue);
    assert.throws(() => headers.append('x', value), invalidValue);
    assert.throws(() => new ServerResponse(null, { headers: { x: value } }),
                  invalidValue);
    assert.throws(() => new ServerResponse(null, { headers: [['x', value]] }),
                  invalidValue);
  }
  // Fetch allows other control characters, and leading and trailing HTTP
  // whitespace (including CR and LF) is stripped before validation.
  headers.set('x-ctl', 'a\x01\x7fb');
  assert.strictEqual(headers.get('x-ctl'), 'a\x01\x7fb');
  headers.set('x-ws', '\r\n\t v \t\r\n');
  assert.strictEqual(headers.get('x-ws'), 'v');
  // Interior whitespace is kept. A long run must not take quadratic time.
  const long = `a${' '.repeat(100_000)}b`;
  headers.set('x-long', `  ${long}  `);
  assert.strictEqual(headers.get('x-long'), long);
  headers.set('x-blank', ' \t\r\n ');
  assert.strictEqual(headers.get('x-blank'), '');
});

test('a function with Symbol.asyncIterator is an async sequence body', async () => {
  const body = Object.assign(() => {}, {
    async *[Symbol.asyncIterator]() { yield [Buffer.from('from function')]; },
  });
  const response = new ServerResponse(body);
  assert.strictEqual(response.headers.get('content-type'), null);
  assert.strictEqual(await text(response), 'from function');
});

test('ServerContext arguments', async () => {
  const server = serve({
    fetch: common.mustCall((ctx) => {
      for (const value of kNonObjects) {
        assert.throws(() => { ctx.serverPriority = value; },
                      invalidObject('serverPriority', value));
        assert.throws(() => ctx.sendInformational(103, value),
                      invalidHeadersInit('headers', value));
      }
      ctx.serverPriority = Object.assign(() => {}, { urgency: 1 });
      assert.deepStrictEqual(ctx.serverPriority,
                             { urgency: 1, incremental: false });
      ctx.serverPriority = null;
      assert.strictEqual(ctx.serverPriority, null);
      return new ServerResponse('ok');
    }),
  }, { port: 0, hostname: '127.0.0.1' });
  await server.ready;
  try {
    const { port } = [...server][0].address;
    const res = await fetch(`http://127.0.0.1:${port}/`);
    assert.strictEqual(res.status, 200);
    assert.strictEqual(await res.text(), 'ok');
  } finally {
    await server.close();
  }
});

test('CONNECT accept() init', async () => {
  const server = serve({
    fetch() { return new ServerResponse(); },
    connect: common.mustCall(async (ctx) => {
      for (const value of kNonObjects) {
        await assert.rejects(ctx.accept(value), invalidObject('init', value));
      }
      const tunnel = await ctx.accept(Object.assign(() => {}, {
        headers: { 'x-accepted': 'yes' },
      }));
      await tunnel.writer.end();
    }),
  }, { port: 0, hostname: '127.0.0.1' });
  await server.ready;
  try {
    const { port } = [...server][0].address;
    const socket = net.connect(port, '127.0.0.1');
    socket.write('CONNECT example.com:443 HTTP/1.1\r\n' +
                 'Host: example.com:443\r\n\r\n');
    const [chunk] = await once(socket, 'data');
    assert.match(chunk.toString(), /^HTTP\/1\.1 200 /);
    assert.match(chunk.toString(), /x-accepted: yes/i);
    socket.destroy();
  } finally {
    await server.close();
  }
});

test('WebSocket upgrade options and close info', async () => {
  const closed = Promise.withResolvers();
  const server = serve({
    fetch() { return new ServerResponse(); },
    connect: common.mustCall(async (ctx) => {
      for (const value of kNonObjects) {
        assert.throws(() => ctx.upgradeWebSocket(value),
                      invalidObject('options', value));
        assert.throws(() => ctx.upgradeWebSocketStream(value),
                      invalidObject('options', value));
      }
      const wss = ctx.upgradeWebSocketStream(null);
      await wss.opened;
      for (const value of kNonObjects) {
        assert.throws(() => wss.close(value), invalidObject('closeInfo', value));
      }
      wss.close(Object.assign(() => {}, { closeCode: 4000, reason: 'bye' }));
      closed.resolve();
    }),
  }, { port: 0, hostname: '127.0.0.1' });
  await server.ready;
  try {
    const { port } = [...server][0].address;
    const client = new WebSocket(`ws://127.0.0.1:${port}/`);
    const [event] = await once(client, 'close');
    assert.strictEqual(event.code, 4000);
    assert.strictEqual(event.reason, 'bye');
    await closed.promise;
  } finally {
    await server.close();
  }
});

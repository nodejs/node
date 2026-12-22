// Flags: --expose-internals
'use strict';
const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');
const {
  Worker, isMainThread, parentPort, workerData,
} = require('worker_threads');

// Clients that are done sending, and for some of them done altogether,
// before the server reads anything: what they sent is read in one turn of
// the event loop, and so is the end of a stream that comes after data that
// fills the read buffer of the server.

if (!isMainThread) {
  const { port, clients, sent, go } = workerData;
  const received = clients.map(() => '');
  let open = clients.length;
  // Returns a function that runs `next` once every client has called it.
  const all = (next) => {
    let pending = clients.length;
    return () => { if (--pending === 0) next(); };
  };
  const connect = (index) => {
    const socket = net.connect(port, '127.0.0.1');
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => { received[index] += chunk; });
    socket.on('error', () => {});
    socket.on('close', () => {
      if (--open === 0) parentPort.postMessage(received);
    });
    return socket;
  };
  // Clients that are `late` connect when the others send.
  const sockets = clients.map(({ late }, index) => (late ? null : connect(index)));
  const send = () => {
    const flushed = all(() => {
      Atomics.store(sent, 0, 1);
      Atomics.notify(sent, 0);
    });
    clients.forEach(({ data, end, reset, late }, index) => {
      const socket = sockets[index] ?? connect(index);
      if (late) {
        socket.on('connect', () => {
          socket.resetAndDestroy();
          flushed();
        });
      } else if (reset) {
        socket.resetAndDestroy();
        flushed();
      } else if (end) {
        socket.end(data, flushed);
      } else {
        socket.write(data, flushed);
      }
    });
  };
  // Every other connection is accepted and served once before anything is
  // sent.
  const served = all(() => {
    received.fill('');
    parentPort.postMessage('ready');
    Atomics.wait(go, 0, 0);
    send();
  });
  for (const socket of sockets) {
    if (socket === null) {
      served();
      continue;
    }
    socket.write('GET /first HTTP/1.1\r\nHost: x\r\n\r\n');
    socket.once('data', served);
  }
  return;
}

const { createBatchedServer } = require('internal/http/batched');

common.expectWarning('ExperimentalWarning',
                     'http.createServer() batched option is an experimental ' +
                     'feature and might change at any time');

// Resolves with what every client received from the moment it sent its
// data until its connection closed.
async function serve(handler, clients, create = createBatchedServer) {
  const server = create((req, res) => {
    if (req.url === '/first') return res.end();
    handler(req, res);
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const sent = new Int32Array(new SharedArrayBuffer(4));
  const go = new Int32Array(new SharedArrayBuffer(4));
  const worker = new Worker(__filename, {
    workerData: { port: server.address().port, clients, sent, go },
  });
  await new Promise((resolve) => worker.once('message', resolve));
  const received = new Promise((resolve) => worker.once('message', resolve));
  Atomics.store(go, 0, 1);
  Atomics.notify(go, 0);
  // This thread reads nothing until the clients are done sending.
  Atomics.wait(sent, 0, 0);
  const texts = await received;
  await new Promise((resolve) => server.close(resolve));
  return texts;
}

function request(path, extra = '') {
  return `GET ${path} HTTP/1.1\r\nHost: x\r\n${extra}\r\n`;
}

// Requests that fill the read buffer of the server exactly, so that the end
// of the stream is read in the same turn. The first one has a body that
// takes the room left.
function fill(requests) {
  const kReadBuffer = 64 * 1024;
  const pad = (length) => 'POST /pad HTTP/1.1\r\nHost: x\r\n' +
    `Content-Length: ${length}\r\n\r\n${'a'.repeat(length)}`;
  const rest = requests.join('');
  const length = kReadBuffer - rest.length - pad(10000).length + 10000;
  const data = pad(length) + rest;
  assert.strictEqual(data.length, kReadBuffer);
  return data;
}

function bodies(text) {
  return text.split('HTTP/1.1 ').slice(1)
    .map((response) => response.slice(response.indexOf('\r\n\r\n') + 4));
}

const tests = [];
function test(name, fn) {
  tests.push({ name, fn });
}

test('a connection reset next to connections with requests', async () => {
  const texts = await serve(common.mustCall((req, res) => res.end('ok'), 2), [
    { data: request('/', 'Connection: close\r\n') },
    { reset: true },
    { data: request('/', 'Connection: close\r\n') },
  ]);
  assert.deepStrictEqual(texts.map(bodies), [['ok'], [], ['ok']]);
});

test('a connection over the limit that is reset before it is accepted',
     async () => {
       const dropped = [];
       const onDrop = common.mustCall((data) => dropped.push(data));
       const texts = await serve(common.mustCall((req, res) => res.end('ok')), [
         { data: request('/', 'Connection: close\r\n') },
         { late: true },
       ], (handler) => {
         const server = http.createServer({ batched: true }, handler);
         server.maxConnections = 1;
         server.on('drop', onDrop);
         return server;
       });
       assert.deepStrictEqual(texts.map(bodies), [['ok'], []]);
       assert.strictEqual(dropped.length, 1);
       assert.strictEqual(dropped[0].localAddress, '127.0.0.1');
       // The address of a client that is gone may be unknown.
       assert.ok(dropped[0].remoteAddress === '127.0.0.1' ||
                 dropped[0].remoteAddress === '');
     });

test('connections destroyed after their clients ended', async () => {
  const responses = [];
  const texts = await serve(common.mustCall((req, res) => {
    responses.push(res);
    if (responses.length < 3) return;
    // The server knows by now that the three clients ended their side.
    for (const res of responses.reverse()) res.destroy();
  }, 3), [
    { data: fill([]), end: true },
    { data: fill([]), end: true },
    { data: fill([]), end: true },
  ]);
  assert.deepStrictEqual(texts, ['', '', '']);
});

test('more pipelined requests than are parsed ahead, then the end', async () => {
  const kRequests = 40;
  const requests = [];
  for (let i = 0; i < kRequests; i++) requests.push(request(`/${i}`));
  const [text] = await serve(common.mustCall((req, res) => {
    res.end(req.url);
  }, kRequests + 1), [{ data: fill(requests), end: true }]);
  const received = bodies(text);
  assert.strictEqual(received.length, kRequests + 1);
  assert.strictEqual(received[0], '/pad');
  assert.strictEqual(received.at(-1), `/${kRequests - 1}`);
});

test('requests behind a response that is still being written', async () => {
  const kLarge = 16 * 1024 * 1024;
  const kRequests = 40;
  const requests = [];
  for (let i = 0; i < kRequests; i++) requests.push(request(`/${i}`));
  const [text] = await serve(common.mustCallAtLeast((req, res) => {
    res.end(req.url === '/pad' ? Buffer.alloc(kLarge, 'a') : req.url);
  }, 32), [{ data: fill(requests), end: true }]);
  const received = bodies(text);
  assert.strictEqual(received[0].length, kLarge);
  // The requests parsed ahead are answered.
  assert.ok(received.length >= 32, `${received.length} responses`);
  assert.strictEqual(received[31], '/30');
});

test('a socket resumed after its client ended', async () => {
  const [text] = await serve(common.mustCall((req, res) => {
    req.socket.pause();
    req.socket.resume();
    req.resume();
    res.end('ok');
  }), [{ data: fill([]), end: true }], (handler) => {
    return http.createServer({ batched: true }, handler);
  });
  assert.deepStrictEqual(bodies(text), ['ok']);
});

test('a response still being written when the next request is aborted', async () => {
  const kLarge = 16 * 1024 * 1024;
  const [text] = await serve(common.mustCall((req, res) => {
    if (req.url === '/pad') return res.end(Buffer.alloc(kLarge, 'a'));
    // Never answered: the client has ended its side.
    req.on('aborted', common.mustCall());
  }, 2), [{ data: fill([request('/unanswered')]), end: true }]);
  assert.strictEqual(text.slice(0, 17), 'HTTP/1.1 200 OK\r\n');
  assert.ok(text.length > kLarge);
  assert.ok(text.length < kLarge + 1024);
  assert.strictEqual(text.at(-1), 'a');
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

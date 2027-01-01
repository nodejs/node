'use strict';
const common = require('../common');

// The socket given to 'connect' and 'upgrade' listeners belongs to them from
// then on. The server has to be done with the responses to requests pipelined
// ahead of the CONNECT or Upgrade before it emits either event.

const assert = require('assert');
const http = require('http');
const net = require('net');
const { AsyncLocalStorage } = require('async_hooks');
const { duplexPair } = require('stream');

const get = (path) => `GET ${path} HTTP/1.1\r\nHost: a\r\n\r\n`;
const upgradeHeaders =
  'GET / HTTP/1.1\r\nHost: a\r\nConnection: upgrade\r\nUpgrade: x\r\n';
const requests = {
  connect: 'CONNECT a:1 HTTP/1.1\r\nHost: a\r\n\r\n',
  upgrade: `${upgradeHeaders}\r\n`,
};
const accepted = 'HTTP/1.1 200 Accepted\r\n\r\n';
const highWaterMark = 16 * 1024;
const early = 'e'.repeat(1024 * 1024);

function collect(stream, callback) {
  let data = '';
  stream.setEncoding('latin1');
  stream.on('data', (chunk) => data += chunk);
  stream.on('end', () => callback(data));
}

function connectNet(server, callback) {
  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port);
    client.on('close', () => server.close());
    callback(client);
  }));
}

function connectDuplex(server, callback) {
  const [client, socket] = duplexPair();
  server.emit('connection', socket);
  callback(client);
}

for (const connect of [connectNet, connectDuplex]) {
  // Every response is written before the event, and what the client sent for
  // the new protocol in the meantime arrives complete and in order.
  for (const [event, request] of Object.entries(requests)) {
    const als = new AsyncLocalStorage();
    const body = 'x'.repeat(1024 * 1024);
    const responses = [];
    let client;

    const server = http.createServer(common.mustCall((req, res) => {
      responses.push(res);
      if (req.url === '/1') {
        setImmediate(() => client.write('-later'));
        als.run('response', setTimeout, () => res.end(body),
                common.platformTimeout(50));
      } else {
        res.end(req.url + body);
      }
    }, 3));

    server.on(event, common.mustCall((req, socket, head) => {
      assert(responses.every((res) => res.writableFinished));
      assert.strictEqual(socket.writableLength, 0);
      assert.strictEqual(als.getStore(), undefined);
      assert.strictEqual(head.toString(), 'head');
      socket.write(accepted);
      socket.once('data', common.mustCall((data) => socket.end(data)));
    }));

    connect(server, common.mustCall((c) => {
      client = c;
      client.write(get('/1') + get('/2') + get('/3') + request + 'head');
      collect(client, common.mustCall((data) => {
        assert.strictEqual(data.match(/HTTP\/1\.1 200 OK/g).length, 3);
        assert(data.endsWith(`/3${body}${accepted}-later`));
        client.end();
      }));
    }));
  }

  // Part of the upgrade request's body is still missing.
  {
    let client;
    let response;
    const server = http.createServer(common.mustCall((req, res) => {
      response = res;
      setImmediate(() => client.write('cd'));
      setTimeout(() => res.end('response'), common.platformTimeout(50));
    }));

    server.on('upgrade', common.mustCall((req, stream, head) => {
      assert(response.writableFinished);
      assert.strictEqual(head.length, 0);
      stream.write(accepted);
      client.write('ef-later');
      collect(req, common.mustCall((body) => {
        assert.strictEqual(body, 'abcdef');
        stream.once('data', common.mustCall((data) => stream.end(data)));
      }));
    }));

    connect(server, common.mustCall((c) => {
      client = c;
      client.write(`${get('/')}${upgradeHeaders}Content-Length: 6\r\n\r\nab`);
      collect(client, common.mustCall((data) => {
        assert(data.endsWith(`response${accepted}-later`));
        client.end();
      }));
    }));
  }

  // The connection is closed by the response, the CONNECT is not served.
  {
    const server = http.createServer(common.mustCall((req, res) => {
      res.setHeader('Connection', 'close');
      setImmediate(() => res.end('response'));
    }));
    server.on('connect', common.mustNotCall());

    connect(server, common.mustCall((client) => {
      client.write(get('/') + requests.connect);
      collect(client, common.mustCall((data) => {
        assert(data.endsWith('response'));
        client.end();
      }));
    }));
  }
}

// More early data arrives than the server is willing to buffer.
for (const [event, request] of Object.entries(requests)) {
  let client;
  const server = http.createServer({
    highWaterMark,
  }, common.mustCall((req, res) => {
    setImmediate(() => client.end(early));
    req.socket.once('pause', common.mustCall(() => res.end('response')));
  }));

  server.on(event, common.mustCall((req, socket) => {
    assert(socket.readableLength < early.length);
    assert(!socket.timeout);
    socket.write(accepted);
    socket.pipe(socket);
  }));

  connectNet(server, common.mustCall((c) => {
    client = c;
    client.write(get('/') + request);
    collect(client, common.mustCall((data) => {
      assert(data.endsWith(`response${accepted}${early}`));
    }));
  }));
}

// Losing the connection closes every response that is still pending.
function testClose(server, request, next) {
  let client;
  let requests = 0;
  server.on('request', common.mustCall((req, res) => {
    res.on('close', common.mustCall());
    if (req.url === '/queued') res.end(Buffer.alloc(1024 * 1024));
    if (++requests === 3) setImmediate(next, client);
  }, 3));

  connectNet(server, common.mustCall((c) => {
    client = c.on('error', () => {}).resume();
    client.write(get('/1') + get('/2') + get('/queued') + request);
  }));
}

for (const [event, request] of [
  ...Object.entries(requests),
  ['upgrade', `${upgradeHeaders}Content-Length: 8\r\n\r\n`],
]) {
  const createServer =
    () => http.createServer().on(event, common.mustNotCall());

  // The client ends, ends after some more data, or resets the connection.
  testClose(createServer(), request, (client) => client.end());
  testClose(createServer(), request, (client) => client.end('data'));
  testClose(createServer(), request, (client) => client.resetAndDestroy());
}

// The client ends behind more early data than the server buffers.
for (const [event, request] of Object.entries(requests)) {
  const requestTimeout = common.platformTimeout(200);
  const server = http.createServer({ highWaterMark, requestTimeout });
  server.on(event, common.mustNotCall());
  testClose(server, request, (client) => client.end(early));
}

// Nobody listens for the event, so the connection is closed right away.
testClose(http.createServer(), requests.connect, () => {});

// The body of the upgrade request keeps being parsed during the wait.
{
  let client;
  let response;
  const server = http.createServer({
    shouldUpgradeCallback: common.mustCall((req) => {
      req.resume().on('end', common.mustCall(() => response.end('response')));
      client.write('b');
      return true;
    }),
  }, common.mustCall((req, res) => response = res));
  server.on('upgrade', common.mustCall((req, socket) => {
    assert(req.complete);
    socket.end(accepted);
  }));

  connectNet(server, common.mustCall((c) => {
    client = c;
    client.write(`${get('/')}${upgradeHeaders}Content-Length: 2\r\n\r\na`);
    collect(client, common.mustCall((data) => {
      assert(data.endsWith(`response${accepted}`));
    }));
  }));
}

// The socket has a 'data' listener of the application and was paused for the
// queued responses when the rest of the request body is read from it.
{
  let client;
  const server = http.createServer(common.mustCall((req, res) => {
    res.end(Buffer.alloc(1024 * 1024));
  }, 3));
  server.on('connection', (socket) => socket.on('data', () => {}));
  server.on('upgrade', common.mustCall((req, stream) => {
    client.write('b-later');
    stream.once('data', common.mustCall((data) => stream.end(data)));
  }));

  connectNet(server, common.mustCall((c) => {
    client = c;
    client.write(`${get('/').repeat(3)}${upgradeHeaders}` +
                 'Content-Length: 2\r\n\r\na');
    collect(client, common.mustCall((data) => {
      assert(data.endsWith('-later'));
    }));
  }));
}

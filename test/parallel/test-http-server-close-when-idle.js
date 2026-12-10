'use strict';

// This tests that `server.close()` also closes the connections that are busy
// when it is called, once they go idle. Such a connection used to revert to
// being a normal keep-alive connection and stay open until `keepAliveTimeout`
// reaped it, long after the server was closed.
//
// Every server below sets `keepAliveTimeout: 0` to disable keep-alive reaping,
// so `server.close()` is the only thing that can end a connection. Without the
// fix it would never end, so rather than waiting for that, every case checks
// that the server ends the connection as soon as its last response finishes.

const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

// Asserts that the server ends the connection of `res` as soon as `res`
// finishes. The connection's own 'finish' listener, which ends it, was added
// before the request handler ran, so it has run by the time this one does.
function assertEndsAfter(res, message) {
  // `res.socket` is not set while `res` is queued behind another response.
  const { socket } = res.req;
  res.on('finish', common.mustCall(() => assert.ok(socket.writableEnded, message)));
}

// Same, for the last connection of `server`, which must then close as well.
function assertClosesAfter(server, res, message) {
  assertEndsAfter(res, message);
  // Emitted once the listening handle and every connection are gone.
  server.on('close', common.mustCall());
}

// `close()` while the request is still being handled. The connection is
// active, so the `closeIdleConnections()` inside `close()` skips it.
{
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    server.close();
    assertClosesAfter(server, res, 'connection closed during a request stayed open');
    res.end('ok');
  }));

  server.listen(0, common.mustCall(() => {
    http.get({ port: server.address().port }, common.mustCall((res) => {
      assert.strictEqual(res.headers.connection, 'close');
      res.resume();
    }));
  }));
}

// `close()` once the request has been received and the handler has returned,
// with the response still pending. The connection is neither idle nor
// mid-request at that moment.
{
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    setTimeout(common.mustCall(() => {
      server.close();
      assertClosesAfter(server, res, 'connection closed between request and response stayed open');
      res.end('ok');
    }), common.platformTimeout(50));
  }));

  server.listen(0, common.mustCall(() => {
    http.get({ port: server.address().port }, common.mustCall((res) => {
      assert.strictEqual(res.headers.connection, 'close');
      res.resume();
    }));
  }));
}

// The server closes the connection itself rather than leaving that to the
// client: a raw socket ignores `Connection: close` and is still sent a FIN.
{
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    server.close();
    assertClosesAfter(server, res, 'connection of a client ignoring `Connection: close` stayed open');
    res.end('ok');
  }));

  server.listen(0, common.mustCall(() => {
    const socket = net.connect(server.address().port, common.mustCall(() => {
      socket.write('GET / HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n');
      socket.resume();
      socket.on('end', common.mustCall(() => socket.end()));
    }));
  }));
}

// `close()` after the response headers have gone out. They advertised
// keep-alive, which cannot be taken back once written, so only the check made
// when the response finishes can close this connection.
{
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    res.writeHead(200, { 'Content-Length': 2 });
    res.write('o');
    res.flushHeaders();

    setTimeout(common.mustCall(() => {
      server.close();
      assertClosesAfter(server, res, 'connection closed after its response headers stayed open');
      res.end('k');
    }), common.platformTimeout(50));
  }));

  server.listen(0, common.mustCall(() => {
    http.get({ port: server.address().port }, common.mustCall((res) => {
      assert.strictEqual(res.headers.connection, 'keep-alive');

      res.setEncoding('utf8');
      let body = '';
      res.on('data', (chunk) => body += chunk);
      res.on('end', common.mustCall(() => assert.strictEqual(body, 'ok')));
    }));
  }));
}

// The cases below talk raw HTTP/1.1 to pipeline requests. `rawClient()`
// collects everything the server sends and hands it over once the server ends
// the connection.
function rawClient(port, onConnect, onEnd) {
  const socket = net.connect(port, common.mustCall(() => onConnect(socket)));
  let data = '';
  socket.setEncoding('latin1');
  socket.on('data', (chunk) => (data += chunk));
  socket.on('end', common.mustCall(() => {
    socket.end();
    onEnd(data);
  }));
  return socket;
}

function request(path) {
  return `GET ${path} HTTP/1.1\r\nHost: localhost\r\n\r\n`;
}

// The `Connection` header of every response in `data`, in order. The response
// bodies in these cases never contain such a line.
function connectionHeaders(data) {
  const prefix = 'Connection: ';
  return data
    .split('\r\n')
    .filter((line) => line.startsWith(prefix))
    .map((line) => line.slice(prefix.length));
}

// Calls `cb` once the server side `socket` has read `bytes` bytes in total.
// The HTTP parser handles data as soon as it is read, so by then any request
// in those bytes has been parsed.
function onceRead(socket, bytes, cb) {
  if (socket.bytesRead >= bytes) {
    cb();
  } else {
    setImmediate(onceRead, socket, bytes, cb);
  }
}

// Pipelined requests that were accepted before `close()` have already run
// their handlers, so every one of them is answered. Only the last response
// says `Connection: close`, and the connection closes after it.
{
  const responses = [];
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    responses.push(res);
    if (responses.length < 3) {
      return;
    }

    server.close();
    assertClosesAfter(server, responses[2], 'connection with accepted pipelined requests stayed open');

    // Answer in order, each once the previous one is done, so that every
    // response writes its headers while it is the one on the socket.
    let i = 0;
    (function next() {
      const res = responses[i++];
      if (res === undefined) return;
      res.on('finish', next);
      res.end(`${i}`);
    })();
  }, 3));

  server.listen(0, common.mustCall(() => {
    rawClient(
      server.address().port,
      (socket) => socket.write(request('/1') + request('/2') + request('/3')),
      common.mustCall((data) => assert.deepStrictEqual(
        connectionHeaders(data), ['keep-alive', 'keep-alive', 'close'])),
    );
  }));
}

// Same, but the queued responses end while they are still queued, before the
// one on the socket. The last one still says `Connection: close`, since it is
// known to be the final response when its headers are written.
{
  const responses = [];
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    responses.push(res);
    if (responses.length < 3) {
      return;
    }

    server.close();
    assertClosesAfter(server, responses[2], 'connection with queued pipelined responses stayed open');

    for (let i = responses.length - 1; i >= 0; i--) {
      responses[i].end(`${i + 1}`);
    }
  }, 3));

  server.listen(0, common.mustCall(() => {
    rawClient(
      server.address().port,
      (socket) => socket.write(request('/1') + request('/2') + request('/3')),
      common.mustCall((data) => {
        assert.deepStrictEqual(
          connectionHeaders(data), ['keep-alive', 'keep-alive', 'close']);
        assert.ok(data.endsWith('\r\n\r\n3'));
      }),
    );
  }));
}

// A request pipelined behind the response that is in flight when the server
// closes is not processed: its handler never runs, so it is not left without
// a response it should have had.
{
  let client;
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    server.close();

    const read = req.socket.bytesRead;
    const late = request('/late');
    client.write(late);

    onceRead(
      req.socket,
      read + late.length,
      common.mustCall(() => {
        assertClosesAfter(server, res, 'connection with a request pipelined after close() stayed open');
        res.end('ok');
      }),
    );
  }));

  server.listen(0, common.mustCall(() => {
    client = rawClient(
      server.address().port,
      (socket) => socket.write(request('/')),
      common.mustCall((data) => assert.deepStrictEqual(connectionHeaders(data), ['close'])),
    );
  }));
}

// Same, but the response headers had already gone out, advertising
// keep-alive, when the server closed. The connection still closes once that
// response is done, without processing the request pipelined behind it.
{
  let client;
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    res.writeHead(200, { 'Content-Length': 2 });
    res.write('o');
    res.flushHeaders();

    setTimeout(common.mustCall(() => {
      server.close();

      const read = req.socket.bytesRead;
      const late = request('/late');
      client.write(late);

      onceRead(req.socket, read + late.length, common.mustCall(() => {
        assertClosesAfter(server, res, 'connection with keep-alive headers sent before close() stayed open');
        res.end('k');
      }));
    }), common.platformTimeout(50));
  }));

  server.listen(0, common.mustCall(() => {
    client = rawClient(
      server.address().port,
      (socket) => socket.write(request('/')),
      common.mustCall((data) => {
        assert.deepStrictEqual(connectionHeaders(data), ['keep-alive']);
        assert.ok(data.endsWith('\r\n\r\nok'));
      }),
    );
  }));
}

// The same goes for an Upgrade or CONNECT request: no 'upgrade' or 'connect'
// event is emitted for it. What the client sends after it is not HTTP and must
// not be parsed as such, in the same chunk or a later one, as that would end
// the response in flight with a parse error. The chunks are written one at a
// time, each once the server has read the previous one.
{
  const scenarios = [
    [
      'GET /ws HTTP/1.1\r\nHost: localhost\r\nConnection: upgrade\r\n' +
        'Upgrade: ws\r\n\r\nnot http',
      'still not http',
    ],
    [
      'CONNECT localhost:80 HTTP/1.1\r\nHost: localhost:80\r\n\r\nnot http',
      'still not http',
    ],
    // The request body is still being read when the request is dropped.
    [
      'POST /ws HTTP/1.1\r\nHost: localhost\r\nConnection: upgrade\r\n' +
        'Upgrade: ws\r\nContent-Length: 4\r\n\r\nbo',
      'dynot http',
      'still not http',
    ],
  ];

  for (const chunks of scenarios) {
    let client;
    const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
      server.close();

      let read = req.socket.bytesRead;
      let i = 0;
      (function next() {
        if (i === chunks.length) {
          assertClosesAfter(server, res, 'connection with an upgrade pipelined after close() stayed open');
          res.end('ok');
          return;
        }
        const chunk = chunks[i++];
        read += chunk.length;
        client.write(chunk);
        onceRead(req.socket, read, next);
      })();
    }));

    server.on('upgrade', common.mustNotCall());
    server.on('connect', common.mustNotCall());
    server.on('clientError', common.mustNotCall());

    server.listen(0, common.mustCall(() => {
      client = rawClient(
        server.address().port,
        (socket) => socket.write(request('/')),
        common.mustCall((data) => {
          assert.deepStrictEqual(connectionHeaders(data), ['close']);
          assert.ok(data.endsWith('\r\n\r\nok'));
        }),
      );
    }));
  }
}

// A request that is still being received when the server closes, with no
// response in flight ahead of it, is processed and answered normally, with
// `Connection: close`.
{
  let client;
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    assertClosesAfter(server, res, 'connection receiving a request during close() stayed open');
    res.end('ok');
  }));

  server.on('connection', common.mustCall((serverSocket) =>
    onceRead(serverSocket, 1, common.mustCall(() => {
      server.close();
      client.write('\r\n');
    }))
  ));

  server.listen(0, common.mustCall(() => {
    client = rawClient(
      server.address().port,
      (socket) => socket.write('GET / HTTP/1.1\r\nHost: localhost\r\n'),
      common.mustCall((data) => assert.deepStrictEqual(connectionHeaders(data), ['close'])),
    );
  }));
}

// `close()` and then `listen()` again while a connection from before is still
// busy. Listening again must not bring that connection back to keep-alive, and
// a connection accepted after the re-listen is a normal keep-alive one.
{
  let old;
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    if (old !== undefined) {
      res.end('new');
      return;
    }

    old = res;
    server.close();
    assertEndsAfter(res, 'connection from before a re-listen stayed open');
    server.listen(0, common.mustCall(() => res.end('old')));
  }, 2));

  server.listen(0, common.mustCall(() => {
    rawClient(server.address().port, (socket) => socket.write(request('/')), common.mustCall((data) => {
      assert.deepStrictEqual(connectionHeaders(data), ['close']);

      const socket = net.connect(server.address().port, common.mustCall(() => {
        socket.write(request('/new'));
      }));
      const onResponse = common.mustCall(() => {
        assert.deepStrictEqual(connectionHeaders(fresh), ['keep-alive']);
        socket.end();
        server.close();
      });
      let fresh = '';
      socket.setEncoding('latin1');
      socket.on('data', (chunk) => {
        fresh += chunk;
        // The response may arrive in more than one chunk.
        if (fresh.endsWith('\r\n\r\nnew')) onResponse();
      });
    }));
  }));
}

// A server that is never listened on, fed connections through
// `emit('connection')`. A `close()` on it must not make every connection
// handed over later close after its first response.
{
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    res.end('ok');
  }, 2));
  server.close(common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_SERVER_NOT_RUNNING');

    const front = net.createServer(common.mustCall((socket) => server.emit('connection', socket)));
    front.listen(0, common.mustCall(() => {
      const socket = net.connect(front.address().port, common.mustCall(() => {
        socket.write(request('/1') + request('/2'));
      }));
      let data = '';
      socket.setEncoding('latin1');
      socket.on('data', (chunk) => {
        data += chunk;
        // Both answered: end the connection from this side.
        if (data.split('\r\n\r\nok').length - 1 === 2) socket.end();
      });
      // Also reached if the server ends the connection early.
      socket.on('end', common.mustCall(() => {
        assert.deepStrictEqual(connectionHeaders(data), ['keep-alive', 'keep-alive']);
        front.close();
      }));
    }));
  }));
}

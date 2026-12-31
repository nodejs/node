'use strict';

// The server stops reading from a connection while there is too much response
// data that waits to be sent. It must cope with users that observe the
// socket and make it read nevertheless.

const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

const get = 'GET / HTTP/1.1\r\nHost: a\r\n\r\n';
const large = Buffer.alloc(200_000);

// Sends requests while the server does not read, and then reads all responses.
function test({ onConnection, stopsReading }) {
  let count = 0;
  let first;
  let serverSocket;

  const server = http.createServer(common.mustCall((req, res) => {
    // The first one stays pending, so the second one is queued by the server and
    // makes it stop reading when it gets the third one. This does not depend on
    // how much the operating system buffers.
    if (++count === 1) first = res;
    else res.end(count === 2 ? large : 'small');
  }, 5));

  server.on('connection', common.mustCall((socket) => {
    serverSocket = socket;
    onConnection(socket);
  }));

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port);
    client.pause();
    client.write(get.repeat(3));

    // Waits until the server got the requests. If it must not get any more, then
    // all that can be done is to give it some time to do so.
    function waitForRequests(expected, callback) {
      if (count < expected) {
        setTimeout(waitForRequests, 10, expected, callback);
      } else if (stopsReading) {
        setTimeout(callback, common.platformTimeout(100));
      } else {
        callback();
      }
    }

    waitForRequests(3, common.mustCall(() => {
      assert.strictEqual(count, 3);
      // More than once: the socket has to stay paused after the first attempt.
      serverSocket.emit('test');
      client.write(get);
      waitForRequests(stopsReading ? 3 : 4, common.mustCall(() => {
        serverSocket.emit('test');
        client.write(get);
        waitForRequests(stopsReading ? 3 : 5, common.mustCall(() => {
          assert.strictEqual(count, stopsReading ? 3 : 5);
          first.end('small');

          let tail = '';
          let responses = 0;
          client.on('data', common.mustCallAtLeast((chunk) => {
            const data = tail + chunk.latin1Slice();
            responses += data.split('HTTP/1.1 200 OK').length - 1;
            tail = data.slice(-14);
            if (responses === 5) {
              client.destroy();
              server.close();
            }
          }));
          client.resume();
        }));
      }));
    }));
  }));
}

// The user resumes the socket. It must not read before the data is sent.
test({
  stopsReading: true,
  onConnection: common.mustCall((socket) => {
    socket.on('data', () => {});
    socket.on('test', common.mustCall(() => socket.resume(), 2));
  }),
});

// More than one listener.
test({
  stopsReading: true,
  onConnection: common.mustCall((socket) => {
    socket.on('data', () => {});
    socket.on('data', () => {});
    socket.on('test', common.mustCall(() => socket.resume(), 2));
  }),
});

// Without a 'data' listener, the parser reads from the handle.
test({
  stopsReading: true,
  onConnection: common.mustCall((socket) => {
    socket.on('test', common.mustCall(() => socket.resume(), 2));
  }),
});

// The user reads explicitly. The requests are processed.
test({
  stopsReading: false,
  onConnection: common.mustCall((socket) => {
    socket.on('readable', common.mustCallAtLeast(() => {
      while (socket.read() !== null);
    }));
  }),
});

// An upgrade while the server does not read. The body arrives in two parts, or
// there is none.
for (const body of ['', 'body']) {
  for (const observe of [true, false]) {
    let client;
    const server = http.createServer(common.mustCall((req, res) => {
      if (!server.first) {
        server.first = res;
        setTimeout(() => res.end('first'), common.platformTimeout(400));
      } else {
        res.end(Buffer.alloc(200_000));
      }
    }, 3));

    server.on('connection', common.mustCall((socket) => {
      if (observe) socket.on('data', () => {});
    }));

    server.on('upgrade', common.mustCall((req, stream) => {
      // The first response is still pending, so the server does not read.
      assert.strictEqual(server.first.writableEnded, false);
      client.write(`${body.slice(2)}upgraded`);
      let received = '';
      stream.on('data', common.mustCallAtLeast((chunk) => {
        received += chunk.latin1Slice();
        if (received === 'upgraded') {
          stream.destroy();
          server.close();
        }
      }));
    }));

    server.listen(0, common.mustCall(() => {
      client = net.connect(server.address().port);
      client.on('error', () => {});
      client.resume();
      client.write(get.repeat(3) +
        'POST / HTTP/1.1\r\nHost: a\r\nConnection: Upgrade\r\nUpgrade: b\r\n' +
        `Content-Length: ${body.length}\r\n\r\n${body.slice(0, 2)}`);
    }));
  }
}

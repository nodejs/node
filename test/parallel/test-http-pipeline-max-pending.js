'use strict';

// A server stops reading from a connection that has too many requests without a
// response, and continues when enough of the responses are finished.

const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');
const { duplexPair } = require('stream');

// Requests that were already read are always processed. This is the maximum size
// of a read, and the number of pending requests from which on reading stops has
// to be less than kMaxPending.
const kReadSize = 64 * 1024;
const kMaxPending = 512;

function maxDispatched(requestSize) {
  return kMaxPending + Math.ceil(kReadSize / requestSize);
}

function get(i) {
  return `GET /${i} HTTP/1.1\r\nHost: a\r\n\r\n`;
}

function post(i, body) {
  return `POST /${i} HTTP/1.1\r\nHost: a\r\n` +
         `Content-Length: ${body.length}\r\n\r\n${body}`;
}

function repeat(count, fn) {
  let result = '';
  for (let i = 0; i < count; i++) result += fn(i);
  return result;
}

// Calls `callback` once the number of requests did not change for a while. If
// that is too early then the tests pass anyway.
function whenStalled(getCount, callback) {
  let last = -1;
  setTimeout(function check() {
    const count = getCount();
    if (count > 0 && count === last) return callback();
    last = count;
    setTimeout(check, common.platformTimeout(50));
  }, common.platformTimeout(50));
}

// Returns a function that parses responses that have the URL as their body, and
// checks that they are in order.
function expectResponses(count, callback) {
  let data = '';
  let next = 0;
  return common.mustCallAtLeast((chunk) => {
    data += chunk;
    let end;
    while ((end = data.indexOf('\n;')) !== -1) {
      const start = data.lastIndexOf('\r\n\r\n', end);
      assert.strictEqual(data.slice(start + 4, end), `/${next++}`);
      data = data.slice(end + 2);
    }
    assert(next <= count);
    if (next === count) callback();
  });
}

function respond(res) {
  const body = `${res.req.url}\n;`;
  res.setHeader('Content-Length', body.length);
  res.end(body);
}

function connectDuplex(server) {
  const [client, socket] = duplexPair();
  server.emit('connection', socket);
  return client;
}

// Sends `count` requests, does not respond before no more arrive, and then
// responds to them in the order given by `take`, which removes a response from
// an array.
function testLimit({ count, request, readBody, take, connect }) {
  const pending = [];
  let dispatched = 0;
  let finished = 0;
  let stalled = false;
  const limit = maxDispatched(request(0).length);
  assert(count > limit * 2);

  const respondToAll = () => {
    while (pending.length > 0) respond(take(pending));
  };

  const server = http.createServer(common.mustCall((req, res) => {
    dispatched++;
    assert(dispatched - finished <= limit,
           `${dispatched - finished} pending requests, limit is ${limit}`);
    res.on('finish', common.mustCall(() => finished++));

    const ready = () => {
      pending.push(res);
      // Later ones are not responded to synchronously either.
      if (stalled && pending.length === 1) setImmediate(respondToAll);
    };

    if (readBody) {
      let length = 0;
      req.on('data', (chunk) => length += chunk.length);
      req.on('end', common.mustCall(() => {
        assert.strictEqual(length, +req.headers['content-length']);
        ready();
      }));
    } else {
      ready();
    }
  }, count));

  const run = common.mustCall((client, done) => {
    client.setEncoding('latin1');
    client.on('data', expectResponses(count, common.mustCall(() => {
      assert.strictEqual(dispatched, count);
      done();
    })));
    const input = repeat(count, request);
    // Streams other than a net.Socket receive each of these as a whole.
    for (let i = 0; i < input.length; i += kReadSize)
      client.write(input.slice(i, i + kReadSize));
    whenStalled(() => dispatched, common.mustCall(() => {
      assert(dispatched < count);
      stalled = true;
      respondToAll();
    }));
  });

  if (connect) return run(connect(server), () => {});

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port);
    run(client, () => {
      client.end();
      server.close();
    });
  }));
}

const inOrder = (array) => array.shift();
const reversed = (array) => array.pop();
const mixed = (array) =>
  array.splice((array.length * 7919) % 104729 % array.length, 1)[0];

for (const take of [inOrder, reversed, mixed]) {
  testLimit({ count: 10_000, request: get, take });

  // Bodies that are read, and bodies that nobody reads.
  for (const readBody of [true, false]) {
    testLimit({
      count: 3000,
      request: (i) => post(i, 'x'.repeat(200)),
      readBody,
      take,
    });
    // Each of these needs multiple reads, so that reading usually stops when
    // the body of the last request is incomplete.
    testLimit({
      count: 1100,
      request: (i) => post(i, 'x'.repeat(100_000)),
      readBody,
      take,
    });
  }
}

// A stream that is not a net.Socket.
testLimit({
  count: 10_000,
  request: get,
  take: inOrder,
  connect: connectDuplex,
});

// The client disconnects while the server does not read.
{
  const responses = [];
  let closedRequests = 0;
  let closedResponses = 0;
  const count = 10_000;

  const server = http.createServer(common.mustCallAtLeast((req, res) => {
    responses.push(res);
    req.on('error', common.mustCallAtLeast((err) => {
      assert.strictEqual(err.code, 'ECONNRESET');
    }, 0));
    req.on('close', common.mustCall(() => closedRequests++));
    res.on('close', common.mustCall(() => closedResponses++));
    res.on('error', common.mustCallAtLeast((err) => {
      assert.strictEqual(err.code, 'ECONNRESET');
    }, 0));
  }, 1));

  server.on('connection', common.mustCall((socket) => {
    socket.on('error', () => {});
    socket.on('close', common.mustCall(() => {
      setImmediate(common.mustCall(() => {
        assert.strictEqual(closedRequests, responses.length);
        assert.strictEqual(closedResponses, responses.length);
        server.close();
      }));
    }));
  }));

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port);
    client.on('error', () => {});
    client.write(repeat(count, get));
    whenStalled(() => responses.length, common.mustCall(() => {
      assert(responses.length <= maxDispatched(get(0).length));
      client.destroy();
      client.on('close', common.mustCall(() => {
        // Writing notices that the client is gone.
        const timer = setInterval(() => {
          if (responses[0].destroyed) return clearInterval(timer);
          responses[0].write('x'.repeat(1000));
        }, 10);
      }));
    }));
  }));
}

// The connection is upgraded after a large number of requests. The server must
// not resume the socket on its own after that.
function testUpgrade({ body, readImmediately, observe, connect }) {
  const count = 1000;
  const responses = [];
  let upgradeStream;

  const server = http.createServer(common.mustCall((req, res) => {
    responses.push(res);
  }, count));

  server.on('upgrade', common.mustCall((req, stream, head) => {
    upgradeStream = stream;
    if (head.length > 0) stream.unshift(head);

    const read = common.mustCall(() => {
      let received = '';
      stream.on('data', common.mustCallAtLeast((chunk) => {
        received += chunk.latin1Slice();
        assert('upgraded'.startsWith(received));
        if (received === 'upgraded') {
          stream.destroy();
          if (!connect) server.close();
        }
      }));
    });
    if (readImmediately) return read();
    responses.at(-1).on('finish', common.mustCall(() => {
      setTimeout(read, common.platformTimeout(50));
    }));
  }));

  // With such a listener, the parser does not read from the handle directly.
  if (observe) {
    server.on('connection', common.mustCall((socket) => {
      socket.on('data', () => {});
    }));
  }

  const run = common.mustCall((client) => {
    client.on('error', () => {});
    client.resume();
    client.write(repeat(count, get) +
                 'POST / HTTP/1.1\r\nHost: a\r\nConnection: Upgrade\r\n' +
                 `Upgrade: b\r\nContent-Length: ${body.length}\r\n\r\n`);
    if (body) client.write(body);
    whenStalled(() => responses.length, common.mustCall(() => {
      assert(upgradeStream);
      client.write('upgraded');
      setTimeout(common.mustCall(() => responses.forEach(respond)),
                 common.platformTimeout(50));
    }));
  });

  if (connect) return run(connect(server));

  server.listen(0, common.mustCall(() => {
    run(net.connect(server.address().port));
  }));
}

for (const body of ['', 'x'.repeat(200_000)]) {
  for (const readImmediately of [true, false]) {
    testUpgrade({ body, readImmediately });
    if (body) testUpgrade({ body, readImmediately, observe: true });
    testUpgrade({ body, readImmediately, connect: connectDuplex });
  }
}

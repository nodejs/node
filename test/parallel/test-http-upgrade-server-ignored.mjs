import * as common from '../common/index.mjs';
import assert from 'node:assert';
import { once } from 'node:events';
import http from 'node:http';
import net from 'node:net';
import { duplexPair } from 'node:stream';
import { text } from 'node:stream/consumers';

// A server that ignores an Upgrade header field keeps using HTTP/1.1 on the
// connection (RFC 9110, Section 7.8). The request is then an ordinary one, so
// its body and everything that follows it have to be parsed as HTTP.

const servers = {
  'no upgrade listener': () => http.createServer(),
  'shouldUpgradeCallback returning false': () => http
    .createServer({ shouldUpgradeCallback: () => false })
    .on('upgrade', common.mustNotCall()),
};

// The parser reads a TCP socket straight from its handle and any other stream
// through 'data' events. Both paths hand the parser the same bytes.
const transports = {
  'TCP socket': async (server) => {
    server.listen(0);
    await once(server, 'listening');
    return net
      .connect(server.address().port)
      .on('close', () => server.close());
  },
  'generic stream': (server) => {
    const [client, socket] = duplexPair();
    server.emit('connection', socket);
    return client;
  },
};

const bodies = {
  'no body': { method: 'GET', framing: '', wire: '', body: '' },
  'a fixed length body': {
    method: 'POST',
    framing: 'Content-Length: 5\r\n',
    wire: 'hello',
    body: 'hello',
  },
  'a chunked body': {
    method: 'POST',
    framing: 'Transfer-Encoding: chunked\r\n',
    wire: '5\r\nhello\r\n0\r\n\r\n',
    body: 'hello',
  },
};

function upgradeRequest({ method, framing, wire }) {
  return `${method} /ignored HTTP/1.1\r\n` +
         'Host: localhost\r\n' +
         'Connection: Upgrade\r\n' +
         'Upgrade: websocket\r\n' +
         `${framing}\r\n${wire}`;
}

function echo(req, res) {
  assert.strictEqual(req.upgrade, false);
  text(req).then(common.mustCall((body) => {
    res.end(`${req.method} ${req.url} ${body}\n`);
  }));
}

// Sends everything in one write, so that the server receives it in one chunk,
// then ends the client side. Resolves with what the server sent before it
// closed the connection.
async function exchange(server, connect, data) {
  const client = await connect(server);
  client.end(data);
  return text(client);
}

for (const [serverName, createServer] of Object.entries(servers)) {
  for (const [transportName, connect] of Object.entries(transports)) {
    for (const [bodyName, request] of Object.entries(bodies)) {
      const server = createServer().on('request', common.mustCall(echo, 2));

      // Let the server finish the responses it owes after the client ends its
      // side. A dropped request then shows up as a missing response instead of
      // a connection that stays open.
      server.httpAllowHalfOpen = true;

      const response = await exchange(
        server,
        connect,
        upgradeRequest(request) +
        'GET /pipelined HTTP/1.1\r\nHost: localhost\r\n\r\n',
      );

      assert.deepStrictEqual(
        response.match(/^\w+ \/\w+ \w*$/gm),
        [`${request.method} /ignored ${request.body}`, 'GET /pipelined '],
        `${serverName}, ${transportName}, ${bodyName}`,
      );
    }

    // A malformed body is reported like the body of any other request.
    {
      const server = createServer().on('request', common.mustCall());

      server.on('clientError', common.mustCall((err, socket) => {
        assert.strictEqual(err.code, 'HPE_INVALID_CHUNK_SIZE');
        socket.end('HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n');
      }));

      const response = await exchange(
        server,
        connect,
        upgradeRequest({ ...bodies['a chunked body'], wire: 'not a chunk\r\n' }),
      );

      assert.match(
        response,
        /^HTTP\/1\.1 400 Bad Request\r\n/,
        `${serverName}, ${transportName}`,
      );
    }
  }
}

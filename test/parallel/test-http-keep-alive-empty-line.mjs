import * as common from '../common/index.mjs';
import assert from 'node:assert';
import { createServer } from 'node:http';
import { connect } from 'node:net';

// This test ensures that data like an empty line (`\r\n`) received by the
// server after a request, does not reset the keep-alive timeout. See
// https://github.com/nodejs/node/issues/58140.

const request = 'GET / HTTP/1.1\r\n' +
                'Host: localhost:3000\r\n' +
                'Content-Length: 0\r\n' +
                '\r\n';
const emptyLine = '\r\n';

const server = createServer(common.mustCall((req, res) => {
  const { socket } = req;

  res.on('finish', common.mustCall(() => {
    const timeout = server.keepAliveTimeout + server.keepAliveTimeoutBuffer;
    assert.strictEqual(socket.timeout, timeout);

    // The parser reads from the socket directly, so there is no event for the
    // empty line. Once it is counted in `bytesRead`, it has been parsed too.
    setImmediate(common.mustCallAtLeast(function check() {
      if (socket.bytesRead < request.length + emptyLine.length) {
        setImmediate(check);
        return;
      }
      assert.strictEqual(socket.timeout, timeout);
      socket.end();
      server.close();
    }));
  }));

  res.writeHead(404);
  res.end();
}));

server.listen(0, common.mustCall(() => {
  const client = connect({
    host: 'localhost',
    port: server.address().port,
  }, common.mustCall(() => {
    client.write(request);

    let response = '';
    let responseReceived = false;

    client.setEncoding('utf-8');
    client.on('data', common.mustCallAtLeast((chunk) => {
      response += chunk;

      // Check if we've received the full header (ending with \r\n\r\n)
      if (!responseReceived && response.includes('\r\n\r\n')) {
        responseReceived = true;
        const statusLine = response.split('\r\n')[0];
        const status = statusLine.split(' ')[1];
        assert.strictEqual(status, '404');
        client.write(emptyLine);
      }
    }));
    client.on('end', common.mustCall(() => {
      assert.ok(responseReceived);
    }));
  }));
}));

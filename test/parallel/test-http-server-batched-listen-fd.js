'use strict';
const common = require('../common');
if (common.isWindows)
  common.skip('Sockets are not inherited as descriptors on Windows');

const assert = require('assert');
const http = require('http');
const net = require('net');
const { spawn } = require('child_process');
const tmpdir = require('../common/tmpdir');

// A batched server listens on the TCP or Unix socket that it inherits as
// descriptor 3.

if (process.argv[2] === 'child') {
  const server = http.createServer({ batched: true }, common.mustCall((req, res) => {
    const address = server.address();
    res.setHeader('Connection', 'close');
    res.end(typeof address === 'string' ? address : `${address.port}`);
    server.close();
  }));
  server.listen({ fd: 3 }, common.mustCall());
  return;
}

function serve(listenOptions, connectOptions, expected) {
  return new Promise((resolve) => {
    const listener = net.createServer(common.mustNotCall());
    listener.listen(listenOptions, common.mustCall(() => {
      const child = spawn(process.execPath, ['--no-warnings', __filename, 'child'], {
        stdio: ['inherit', 'inherit', 'inherit', listener._handle],
      });
      let received = '';
      const client = net.connect(connectOptions(listener), common.mustCall(() => {
        client.write('GET / HTTP/1.1\r\nHost: x\r\n\r\n');
      }));
      client.setEncoding('latin1');
      client.on('data', (chunk) => { received += chunk; });
      // The connection waits in the backlog for the child to accept it.
      listener.close();
      child.on('exit', common.mustCall((code, signal) => {
        assert.strictEqual(signal, null);
        assert.strictEqual(code, 0);
        assert.match(received, /^HTTP\/1\.1 200 OK\r\n/);
        assert.strictEqual(received.slice(received.indexOf('\r\n\r\n') + 4),
                           expected(connectOptions(listener)));
        resolve();
      }));
    }));
  });
}

(async () => {
  let port;
  await serve({ port: 0, host: '127.0.0.1' }, (listener) => {
    port ??= listener.address().port;
    return { port, host: '127.0.0.1' };
  }, ({ port }) => `${port}`);

  tmpdir.refresh();
  await serve({ path: common.PIPE }, () => ({ path: common.PIPE }),
              ({ path }) => path);
})().then(common.mustCall());

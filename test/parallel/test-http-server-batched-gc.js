// Flags: --expose-gc
'use strict';
const common = require('../common');
const { gcUntil } = require('../common/gc');
const http = require('http');
const net = require('net');

// A batched server that was closed can be collected.

common.expectWarning('ExperimentalWarning',
                     'http.createServer() batched option is an experimental ' +
                     'feature and might change at any time');

async function served() {
  const server = http.createServer({ batched: true },
                                   common.mustCall((req, res) => res.end('ok')));
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  await new Promise((resolve) => {
    const socket = net.connect(server.address().port, '127.0.0.1');
    socket.on('close', resolve);
    socket.resume();
    socket.end('GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  });
  await new Promise((resolve) => server.close(resolve));
  return new WeakRef(server);
}

(async () => {
  const server = await served();
  await gcUntil('closed batched HTTP server',
                () => server.deref() === undefined);
})().then(common.mustCall());

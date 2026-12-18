// Test the speed of accepting and tearing down connections on a net.Server.
'use strict';

const common = require('../common.js');
const net = require('net');

const bench = common.createBenchmark(main, {
  n: [1e5],
  concurrency: [1, 100],
}, {
  test: { n: 100 },
});

function main({ n, concurrency }) {
  // The connections are reset so that they do not linger in TIME_WAIT, which
  // would otherwise exhaust the ephemeral ports.
  const server = net.createServer((socket) => {
    socket.resetAndDestroy();
  });

  let port;
  let started = 0;
  let finished = 0;

  function connect() {
    started++;
    const socket = net.connect(port, '127.0.0.1');
    socket.resume();
    // The reset may surface as ECONNRESET.
    socket.on('error', () => {});
    socket.on('close', onclose);
  }

  function onclose() {
    if (++finished === n) {
      bench.end(n);
      server.close();
      return;
    }
    if (started < n)
      connect();
  }

  server.listen(0, '127.0.0.1', () => {
    port = server.address().port;
    bench.start();
    for (let i = 0; i < concurrency && i < n; i++)
      connect();
  });
}

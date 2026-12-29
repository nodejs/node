// This tests that the connection to the proxy server is closed by the client
// when the proxy rejects the CONNECT request with a non-200 status code.

import * as common from '../common/index.mjs';
import assert from 'node:assert';
import { once } from 'events';
import net from 'node:net';

if (!common.hasCrypto)
  common.skip('missing crypto');

// https must be dynamically imported so that builds without crypto support
// can skip it.
const { default: https } = await import('node:https');

// The proxy keeps its side of the connection open after rejecting the tunnel.
const proxy = net.createServer(common.mustCall((socket) => {
  socket.once('data', common.mustCall(() => {
    socket.write('HTTP/1.1 403 Forbidden\r\n\r\n');
  }));
  socket.on('close', common.mustCall(() => proxy.close()));
}));
proxy.listen(0);
await once(proxy, 'listening');

const agent = new https.Agent({
  proxyEnv: {
    HTTPS_PROXY: `http://localhost:${proxy.address().port}`,
  },
});

https.get({
  hostname: 'localhost',
  port: 1,
  agent,
}, common.mustNotCall()).on('error', common.mustCall((err) => {
  assert.strictEqual(err.code, 'ERR_PROXY_TUNNEL');
  assert.strictEqual(err.statusCode, 403);
}));

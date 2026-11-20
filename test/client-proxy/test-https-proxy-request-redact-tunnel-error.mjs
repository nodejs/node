// A proxy URL that parses without userinfo, because an unencoded '#' or '?'
// moved the credentials into the fragment or the query, must not be echoed
// verbatim when the tunnel cannot be established. The proxy is configured
// through the Agent proxyEnv option, as NODE_USE_ENV_PROXY rejects such URLs.

import * as common from '../common/index.mjs';
import assert from 'node:assert';
import { once } from 'events';
import http from 'node:http';
import { runProxiedRequest } from '../common/proxy-server.js';

if (!common.hasCrypto)
  common.skip('missing crypto');

const proxy = http.createServer(common.mustNotCall());
proxy.on('connect', common.mustCall((req, socket) => {
  assert.strictEqual(req.headers['proxy-authorization'], undefined);
  socket.end('HTTP/1.1 407 Proxy Authentication Required\r\n' +
             'Proxy-Authenticate: Basic realm="proxy"\r\n\r\n');
}, 2));
proxy.listen(0);
await once(proxy, 'listening');

const { port } = proxy.address();
for (const separator of ['#', '?']) {
  const { code, signal, stderr } = await runProxiedRequest({
    AGENT_TIMEOUT: 10_000,
    REQUEST_URL: 'https://example.com/test',
    HTTPS_PROXY: `http://localhost:${port}${separator}alice:Hush-Secret@proxy.example.com:8080`,
  });

  assert.match(stderr, /407 Proxy Authentication Required/);
  assert.doesNotMatch(stderr, /alice|Hush|Secret/);
  assert.match(stderr, /\[redacted\]@/);
  assert.strictEqual(code, 0);
  assert.strictEqual(signal, null);
}

proxy.close();

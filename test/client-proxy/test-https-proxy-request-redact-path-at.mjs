// A proxy URL that parses without userinfo but carries an '@' in its path must
// keep its host: redactProxyUrl used to strip everything up to the last '@',
// turning `http://host:port/a@b` into `http://[redacted]@b`. Real userinfo is
// still redacted, and the path '@' after it survives.

import * as common from '../common/index.mjs';
import assert from 'node:assert';
import { once } from 'events';
import http from 'node:http';
import { runProxiedRequest } from '../common/proxy-server.js';

if (!common.hasCrypto) {
  common.skip('missing crypto');
}

const proxy = http.createServer(common.mustNotCall());
proxy.on('connect', common.mustCall((req, socket) => {
  socket.end('HTTP/1.1 407 Proxy Authentication Required\r\n' +
             'Proxy-Authenticate: Basic realm="proxy"\r\n\r\n');
}, 2));
proxy.listen(0);
await once(proxy, 'listening');

const { port } = proxy.address();

// The '@' belongs to the path: the host must survive untouched.
{
  const { code, signal, stderr } = await runProxiedRequest({
    AGENT_TIMEOUT: 10_000,
    REQUEST_URL: 'https://example.com/test',
    HTTPS_PROXY: `http://localhost:${port}/a@b`,
  });

  assert.match(stderr, /407 Proxy Authentication Required/);
  assert.ok(stderr.includes(`via http://localhost:${port}/a@b:`), stderr);
  assert.doesNotMatch(stderr, /\[redacted\]/);
  assert.strictEqual(code, 0);
  assert.strictEqual(signal, null);
}

// Real userinfo is redacted and the path '@' after it is kept.
{
  const { code, signal, stderr } = await runProxiedRequest({
    AGENT_TIMEOUT: 10_000,
    REQUEST_URL: 'https://example.com/test',
    HTTPS_PROXY: `http://alice:Hush-Secret@localhost:${port}/a@b`,
  });

  assert.match(stderr, /407 Proxy Authentication Required/);
  assert.doesNotMatch(stderr, /alice|Hush|Secret/);
  assert.ok(stderr.includes(`via http://localhost:${port}/a@b:`), stderr);
  assert.strictEqual(code, 0);
  assert.strictEqual(signal, null);
}

proxy.close();

// An '@' in the pathname of an otherwise valid proxy URL is not credential
// material: redactProxyUrl must keep the host in error messages instead of
// swallowing everything up to the last '@'. Regression test for #68209.

import * as common from '../common/index.mjs';
import assert from 'node:assert';
import { once } from 'node:events';
import net from 'node:net';
import https from 'node:https';

async function tunnelError(proxyUrl) {
  const server = net.createServer(common.mustCall((socket) => {
    socket.once('data', () => {
      socket.end('HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\n\r\n');
    });
  }));
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  const port = server.address().port;
  const url = proxyUrl.replace('<port>', `${port}`);
  const expected = `http://127.0.0.1:${port}/a@b`;
  const error = await new Promise((resolve) => {
    https.request('https://example.com/', {
      agent: new https.Agent({ proxyEnv: { HTTPS_PROXY: url } }),
    }).on('error', resolve).end();
  });
  server.close();
  return { error, expected };
}

for (const proxyUrl of [
  'http://127.0.0.1:<port>/a@b',
  'http://alice:S3cr3t@127.0.0.1:<port>/a@b',
]) {
  const { error, expected } = await tunnelError(proxyUrl);
  assert.ok(error.message.includes(expected),
            `expected ${JSON.stringify(expected)} in ` +
            `${JSON.stringify(error.message)}`);
  assert.doesNotMatch(error.message, /\[redacted\]/);
  assert.doesNotMatch(error.message, /alice|S3cr3t/);
}

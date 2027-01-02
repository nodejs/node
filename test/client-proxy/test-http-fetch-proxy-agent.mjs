import * as common from '../common/index.mjs';
import fixtures from '../common/fixtures.js';
import assert from 'node:assert';
import http from 'node:http';
import { startTestServers } from '../common/proxy-server.js';

const { proxyLogs, proxyUrl, shutdown, httpEndpoint, httpsEndpoint } = await startTestServers({
  httpEndpoint: true,
  httpsEndpoint: common.hasCrypto,
});

async function check(url, options) {
  const res = await fetch(url, options);
  assert.strictEqual(await res.text(), 'Hello world');
  return proxyLogs.splice(0);
}

// Single request.
{
  const dispatcher = new http.FetchProxyAgent({ uri: proxyUrl, token: 'Bearer secret' });
  const logs = await check(httpEndpoint.requestUrl, { dispatcher });
  assert.strictEqual(logs.length, 1);
  assert.strictEqual(logs[0].method, 'GET');
  assert.strictEqual(logs[0].url, httpEndpoint.requestUrl);
  assert.strictEqual(logs[0].headers['proxy-authorization'], 'Bearer secret');
  await dispatcher.close();

  // Other requests are not affected.
  assert.deepStrictEqual(await check(httpEndpoint.requestUrl), []);
}

// Global dispatcher.
{
  const previous = http.getGlobalDispatcher();
  const dispatcher = new http.FetchProxyAgent(proxyUrl);
  http.setGlobalDispatcher(dispatcher);
  assert.strictEqual((await check(httpEndpoint.requestUrl)).length, 1);

  http.setGlobalDispatcher(previous);
  assert.deepStrictEqual(await check(httpEndpoint.requestUrl), []);
  await dispatcher.close();
}

// Requests to https: URLs are tunneled.
if (common.hasCrypto) {
  const dispatcher = new http.FetchProxyAgent({
    uri: proxyUrl,
    requestTls: { ca: fixtures.readKey('fake-startcom-root-cert.pem') },
  });
  const logs = await check(httpsEndpoint.requestUrl, { dispatcher });
  assert.strictEqual(logs.length, 1);
  assert.strictEqual(logs[0].method, 'CONNECT');
  assert.strictEqual(logs[0].url, httpsEndpoint.serverHost);
  await dispatcher.close();
}

await http.getGlobalDispatcher().close();
shutdown();

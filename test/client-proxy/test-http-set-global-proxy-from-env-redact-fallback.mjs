// Proxy credentials must not appear in the error thrown by
// http.setGlobalProxyFromEnv() when a protocol is missing from the given
// object and the fallback value from process.env cannot be parsed.

import '../common/index.mjs';
import assert from 'node:assert';
import http from 'node:http';
import { inspect } from 'node:util';

const badUrl = 'http://alice:Hush/Secret@::bad';
const proxyVars = [
  'http_proxy', 'HTTP_PROXY', 'https_proxy', 'HTTPS_PROXY',
  'no_proxy', 'NO_PROXY',
];

function check(envVar, proxyEnv) {
  for (const name of proxyVars) delete process.env[name];
  process.env[envVar] = badUrl;

  let error;
  try {
    http.setGlobalProxyFromEnv(proxyEnv);
  } catch (err) {
    error = err;
  }
  delete process.env[envVar];

  const label = `${envVar} with ${JSON.stringify(proxyEnv)}`;
  assert.strictEqual(error?.code, 'ERR_INVALID_URL', label);
  assert.strictEqual(typeof error.input, 'string', label);
  assert.match(error.input, /\[redacted\]@/, label);
  const output = `${error.message} ${error.input} ${inspect(error)}`;
  for (const fragment of ['alice', 'Hush', 'Secret']) {
    assert.ok(!output.includes(fragment),
              `${label} leaked ${fragment}: ${JSON.stringify(output)}`);
  }
}

check('HTTPS_PROXY', { http_proxy: 'http://localhost:8080' });
check('https_proxy', { HTTP_PROXY: 'http://localhost:8080' });
check('HTTP_PROXY', { https_proxy: 'http://localhost:8080' });
check('http_proxy', { HTTPS_PROXY: 'http://localhost:8080' });

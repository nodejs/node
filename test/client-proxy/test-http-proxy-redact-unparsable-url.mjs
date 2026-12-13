// Proxy credentials must not appear in ERR_PROXY_INVALID_CONFIG messages
// when the proxy URL cannot be parsed, or parses without userinfo, because
// the credentials contain characters that end the authority early (such as
// an unencoded '/', '\', '?' or '#') or the scheme separator is malformed.

import * as common from '../common/index.mjs';
import assert from 'node:assert';
import { spawnSync } from 'node:child_process';
import http from 'node:http';

// Every proxy URL below carries the user name 'alice' and a password that
// contains 'Hush' and 'Secret'. None of them may survive in a message.
const urls = [
  // Unencoded '/' in the password.
  'http://alice:Hush/Secret@proxy.example.com:8080',
  'http://alice:Hush/Secret@::bad',
  'HTTP://alice:Hush/Secret@proxy.example.com:8080',
  // Repeated '/' in the password.
  'http://alice:Hush//Secret@proxy.example.com:8080',
  // '@' followed by '/' in the password.
  'http://alice:Hush@::bad/Secret/tail@proxy.example.com',
  // Line breaks, alone or together with an unencoded '/'.
  'http://alice:Hush/Secret\n@proxy.example.com:8080',
  'http://alice:Hush/Secret\r@proxy.example.com:8080',
  'http:/\n/alice:Hush-Secret@::bad',
  // Line breaks in URLs that parse without userinfo once the line break is
  // removed: the credentials end up in the scheme, query or fragment.
  'alice:Hush-Secret@localhost:8080\n',
  'http://alice?Hush-Secret@localhost:8080\n',
  'http://alice:123#Hush-Secret@localhost:8080\n',
  // Backslash, single slash and missing scheme separators.
  'http:\\\\alice:Hush-Secret@::bad',
  'http:/alice:Hush-Secret@::bad',
  '1alice:Hush-Secret@localhost:8080',
];

function assertRedacted(message, url, entry) {
  const label = `${entry} with ${JSON.stringify(url)}`;
  for (const fragment of ['alice', 'Hush', 'Secret']) {
    assert.ok(!message.includes(fragment),
              `${label} leaked ${fragment}: ${JSON.stringify(message)}`);
  }
  assert.match(message, /\[redacted\]@/, label);
}

function assertInvalidConfig(fn, url, entry) {
  let error;
  try {
    fn();
  } catch (err) {
    error = err;
  }
  assert.strictEqual(error?.code, 'ERR_PROXY_INVALID_CONFIG',
                     `${entry} with ${JSON.stringify(url)} did not throw`);
  assertRedacted(error.message, url, entry);
}

const { default: https } = common.hasCrypto ?
  await import('node:https') : { default: null };

for (const url of urls) {
  assertInvalidConfig(() => http.setGlobalProxyFromEnv({ http_proxy: url }),
                      url, 'setGlobalProxyFromEnv(http_proxy)');
  assertInvalidConfig(() => http.setGlobalProxyFromEnv({ https_proxy: url }),
                      url, 'setGlobalProxyFromEnv(https_proxy)');
  // The agents ignore values that do not start with http:// or https://,
  // unless they contain a line break.
  if (/^https?:\/\/|[\r\n]/.test(url)) {
    assertInvalidConfig(() => new http.Agent({ proxyEnv: { HTTP_PROXY: url } }),
                        url, 'http.Agent');
    if (https) {
      assertInvalidConfig(
        () => new https.Agent({ proxyEnv: { HTTPS_PROXY: url } }),
        url, 'https.Agent');
    }
  }

  // With NODE_USE_ENV_PROXY the proxy configuration is read before any user
  // code runs, so the error can only end up on stderr. Depending on the
  // value, it comes from the http agent or from the fetch dispatcher.
  const child = spawnSync(process.execPath, ['-e', 'require("http")'], {
    env: { ...process.env, NODE_USE_ENV_PROXY: '1', http_proxy: url },
    encoding: 'utf8',
  });
  assert.match(child.stderr, /ERR_PROXY_INVALID_CONFIG|ERR_INVALID_URL/);
  assertRedacted(child.stderr, url, 'NODE_USE_ENV_PROXY');
  assert.strictEqual(child.stdout, '');
  assert.notStrictEqual(child.status, 0);
}

// Values without credentials keep being reported as they are.
{
  let error;
  try {
    http.setGlobalProxyFromEnv({ http_proxy: 'http://host:port' });
  } catch (err) {
    error = err;
  }
  assert.strictEqual(error?.code, 'ERR_PROXY_INVALID_CONFIG');
  assert.strictEqual(error.message, 'http://host:port');
}

// Flags: --allow-natives-syntax
'use strict';

require('../common');
const assert = require('node:assert');
const { urlToHttpOptions } = require('node:url');

const plainUrl = new URL('http://example.com/a/b?c=1#d');
const portAuthUrl = new URL('http://user:pass@example.com:8080/a/b?c=1#d');
const extendedUrl = new URL('http://example.com/a');
extendedUrl.headers = { 'x-test': '1' };
extendedUrl.method = 'POST';

const duckTypedUrl = {
  href: 'http://example.com/a',
  protocol: 'http:',
  hostname: 'example.com',
  pathname: '/a',
  port: '',
  username: '',
  password: '',
  search: '',
  hash: '',
};

for (let i = 0; i < 20; i++) {
  for (const input of [plainUrl, portAuthUrl, extendedUrl, duckTypedUrl]) {
    const opts = urlToHttpOptions(input);
    assert.strictEqual(Object.getPrototypeOf(Object.getPrototypeOf(opts)), null);
    assert.strictEqual(eval('%HasFastProperties(opts)'), true);
  }
}

assert.strictEqual(
  eval('%HaveSameMap(urlToHttpOptions(plainUrl), urlToHttpOptions(plainUrl))'),
  true,
);
assert.strictEqual(
  eval('%HaveSameMap(urlToHttpOptions(portAuthUrl), urlToHttpOptions(portAuthUrl))'),
  true,
);

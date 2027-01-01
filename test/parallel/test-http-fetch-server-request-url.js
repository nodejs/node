// Flags: --expose-internals
'use strict';

// The request URL of the Fetch Server API is built without the URL parser
// when it would be serialized as received. Check that the result is always
// the one of the URL parser.

const common = require('../common');
if (!common.hasHttpServe) common.skip('missing Fetch Server API');

const assert = require('assert');
const { requestUrl } = require('internal/http/serve/util');

function expected(scheme, authority, target) {
  try {
    return { href: new URL(`${scheme}://${authority}${target}`).href };
  } catch (error) {
    return { error: error.code };
  }
}

function actual(scheme, authority, target) {
  try {
    return { href: requestUrl(scheme, authority, target) };
  } catch (error) {
    return { error: error.code };
  }
}

function check(scheme, authority, target) {
  assert.deepStrictEqual(actual(scheme, authority, target),
                         expected(scheme, authority, target),
                         `${scheme}://${authority}${target}`);
}

const authorities = [
  'example.com', 'example.com:8080', 'example.com:80', 'example.com:443',
  'example.com:', 'example.com:0', 'example.com:080', 'example.com:65535',
  'example.com:65536', 'example.com:123456', 'example.com:8a',
  'EXAMPLE.com', 'Example.COM:8080', 'example.com.', '.example.com',
  'a..b', 'xn--nxasmq6b.com', 'xn--a.com', 'a-b.c-d', '-a.b', 'a_b.com',
  '127.0.0.1', '127.0.0.1:3000', '127.1', '127.0.0.01', '0x7f.0.0.1',
  '256.0.0.1', '1.2.3.4.5', '1.2.3', 'a.123', '123', '0', '0x10',
  'a.0x10', '[::1]', '[::1]:8080', '[0:0::1]', 'localhost', 'localhost:80',
  'user@host', 'ho st', 'ho%41st', 'host/path', 'host?q', 'host#f', '',
  'ex\u00e4mple.com', 'example.com:8080:9',
];

const targets = [
  '/', '/a/b', '/a//b', '//a', '/a?b=c', '/a?b=c&d=e', '/?', '/a?',
  '/.', '/..', '/./a', '/a/./b', '/a/../b', '/a/.', '/a/..', '/.a', '/..a',
  '/a.', '/a..', '/.well-known/x', '/a/.?q', '/a/..?q', '/?/..', '/?./',
  '/%2e', '/%2E', '/%2e%2e', '/.%2e', '/a/%2e/b', '/%2e/', '/a%2eb',
  '/%2f', '/%', '/%zz', '/%41', '/a b', '/a"b', '/a#b', '/a<b>', '/a\\b',
  '/a^b', '/a`b', '/a{b}', '/a|b', "/a'b", "/?a'b", '/?a b', '/?a"b',
  '/?a#b', '/?a<b', '/?a`b', '/?a{b}', '/?a|b', '/?a^b', '/a\tb',
  '/\u00e4', '/?\u00e4', '/a;b', '/a,b', '/a!b$c&d(e)f*g+h=i:j@k~l',
  '/?a!b$c&d(e)f*g+h=i:j@k~l/?', 'a', '', '*', '?q',
];

for (const scheme of ['http', 'https']) {
  for (const authority of authorities) {
    for (const target of targets) {
      check(scheme, authority, target);
    }
  }
}

// Random combinations of the characters around each rule.
const hostChars = 'ab0x9.-:AZ_%[]';
const targetChars = '/.?%2eE#a "\'\\^`{}|<>;:@!$&*+=~\u00e4\t';

function random(chars, maxLength) {
  let result = '';
  const length = Math.floor(Math.random() * (maxLength + 1));
  for (let i = 0; i < length; i++) {
    result += chars[Math.floor(Math.random() * chars.length)];
  }
  return result;
}

for (let i = 0; i < 20000; i++) {
  check(i % 2 === 0 ? 'http' : 'https',
        random(hostChars, 12), `/${random(targetChars, 12)}`);
}

// Combinations that mostly take the path without the URL parser.
const ports = ['', ':80', ':443', ':8080', ':1', ':65535'];
for (let i = 0; i < 20000; i++) {
  check(i % 2 === 0 ? 'http' : 'https',
        `${random('ab0.-', 8) || 'a'}${ports[i % ports.length]}`,
        `/${random('/.?%2ea', 10)}`);
}

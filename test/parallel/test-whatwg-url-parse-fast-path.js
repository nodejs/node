'use strict';

// Covers the URL constructor parse paths that avoid a UTF-8 copy and/or
// reuse the input string when it is already a serialized ASCII href.

const { hasIntl } = require('../common');
const assert = require('assert');
const util = require('util');

const alreadySerialized = [
  'https://nodejs.org/en/blog/',
  'http://nodejs.org:89/docs/latest/api/foo/bar/qua/13949281/0f28b/' +
    '/5d49/b3020/url.html#test?payload1=true&payload2=false&test=1' +
    '&benchmark=3&foo=38.38.011.293&bar=1234834910480&test=19299&3992&' +
    'key=f5c65e1e98fe07e648249ad41e1cfdb0',
  'https://user:pass@example.com/path?search=1',
  'file:///foo/bar/test/node.js',
  'ws://localhost:9229/f46db715-70df-43ad-a359-7f9949f39868',
];

for (const href of alreadySerialized) {
  const url = new URL(href);
  assert.strictEqual(url.href, href);
  assert.strictEqual(URL.parse(href).href, href);
  assert.strictEqual(URL.canParse(href), true);
}

// Special-scheme URLs with an empty path gain a trailing slash.
{
  const url = new URL('https://example.com');
  assert.strictEqual(url.href, 'https://example.com/');
  assert.strictEqual(url.pathname, '/');
}

// Dot-segment normalization must still rewrite the path.
{
  const url = new URL('https://example.org/./a/../b/./c');
  assert.strictEqual(url.href, 'https://example.org/b/c');
  assert.strictEqual(url.pathname, '/b/c');
}

// Relative resolution against a base URL.
{
  const url = new URL('/path?x=1#h', 'https://example.com:8443/base');
  assert.strictEqual(url.href, 'https://example.com:8443/path?x=1#h');
  assert.strictEqual(url.host, 'example.com:8443');
}

// Non-string input is still stringified.
{
  const url = new URL({ toString: () => 'https://example.com/from-object' });
  assert.strictEqual(url.href, 'https://example.com/from-object');
}

// Invalid input still throws from the constructor and is null from parse().
{
  assert.throws(() => new URL('not a url'), {
    code: 'ERR_INVALID_URL',
    name: 'TypeError',
  });
  assert.strictEqual(URL.parse('not a url'), null);
  assert.strictEqual(URL.canParse('not a url'), false);
}

// Unpaired surrogates must not be returned as-is from href.
{
  const input = 'https://example.com/\uD800';
  const url = new URL(input);
  assert.notStrictEqual(url.href, input);
  assert.ok(url.href.startsWith('https://example.com/'));
}

if (hasIntl) {
  const url = new URL('http://你好你好.在线');
  assert.ok(url.hostname.startsWith('xn--'));
  assert.ok(url.href.startsWith('http://xn--'));
}

// Setters re-parse the existing href; keep component updates correct.
{
  const url = new URL('https://example.com/old');
  url.pathname = '/new';
  url.search = 'q=1';
  url.hash = 'frag';
  assert.strictEqual(url.href, 'https://example.com/new?q=1#frag');
  assert.strictEqual(url.pathname, '/new');
  assert.strictEqual(url.search, '?q=1');
  assert.strictEqual(url.hash, '#frag');
}

// Base URL cache hits, MRU rotation, eviction (> 4 entries), > 256-byte bases,
// non-ASCII Latin-1 and two-byte inputs/bases, and ConsString inputs.
{
  const bases = [
    'https://a.example.com',
    'https://b.example.com/dir/',
    'https://c.example.com:8443/base',
    'https://d.example.com/x/y',
    'https://e.example.com/evict',
    `https://long.example.com/${'a'.repeat(300)}/`,
  ];

  // Warm up enough iterations to exercise V8 Fast API (FastParse / FastParseWithBase).
  for (let i = 0; i < 2000; i++) {
    const base = bases[i % bases.length];
    const rel = `/item/${i}?q=${i}#h`;
    const u1 = new URL(rel, base);
    const u2 = URL.parse(rel, base);
    assert.strictEqual(u1.pathname, `/item/${i}`);
    assert.strictEqual(u1.search, `?q=${i}`);
    assert.strictEqual(u1.hash, '#h');
    assert.strictEqual(u2.href, u1.href);

    const abs = `https://example.com/p/${i}?k=v`;
    const u3 = new URL(abs);
    const u4 = URL.parse(abs);
    assert.strictEqual(u3.href, abs);
    assert.strictEqual(u4.href, abs);
    assert.strictEqual(URL.parse('::not-a-url::'), null);
  }

  // Non-ASCII Latin-1 (one-byte) input and base must fall back cleanly.
  const latin1Input = '/caf\u00E9';
  const latin1Base = 'https://example.com/r\u00E9sum\u00E9/';
  const uLatin1 = new URL(latin1Input, latin1Base);
  assert.strictEqual(uLatin1.href, 'https://example.com/caf%C3%A9');
  assert.strictEqual(URL.parse(latin1Input, latin1Base).href, uLatin1.href);

  const uRelLatin1 = new URL('page', latin1Base);
  assert.strictEqual(uRelLatin1.href, 'https://example.com/r%C3%A9sum%C3%A9/page');

  // Invalid base URL returns null from URL.parse and throws ERR_INVALID_URL with base from new URL.
  assert.strictEqual(URL.parse('/path', 'not-a-base'), null);
  assert.throws(() => new URL('/path', 'not-a-base'), (err) => {
    assert.strictEqual(err.name, 'TypeError');
    assert.strictEqual(err.code, 'ERR_INVALID_URL');
    assert.strictEqual(err.input, '/path');
    assert.strictEqual(err.base, 'not-a-base');
    assert.strictEqual(`${err}`, 'TypeError: Invalid URL');
    return true;
  });
}

// Getters across schemes, empty hosts, credentials, ports, and blob: origins.
{
  const cases = [
    ['http://example.com/a', 'http:', 'http://example.com', 'example.com', 'example.com', ''],
    ['https://example.com:8443/a', 'https:', 'https://example.com:8443', 'example.com:8443', 'example.com', '8443'],
    ['https://user:pass@example.com:8443/a', 'https:', 'https://example.com:8443', 'example.com:8443', 'example.com', '8443'],
    ['ws://example.com/s', 'ws:', 'ws://example.com', 'example.com', 'example.com', ''],
    ['wss://example.com/s', 'wss:', 'wss://example.com', 'example.com', 'example.com', ''],
    ['ftp://example.com/f', 'ftp:', 'ftp://example.com', 'example.com', 'example.com', ''],
    ['file:///tmp/test', 'file:', 'null', '', '', ''],
    ['javascript:void(0)', 'javascript:', 'null', '', '', ''],
    ['git:', 'git:', 'null', '', '', ''],
    ['foo://user@host/path', 'foo:', 'null', 'host', 'host', ''],
    ['foo:///path', 'foo:', 'null', '', '', ''],
    ['blob:https://example.com/550e8400-e29b-41d4-a716-446655440000', 'blob:', 'https://example.com', '', '', ''],
    ['blob:file:///tmp/x', 'blob:', 'null', '', '', ''],
  ];

  for (const [href, protocol, origin, host, hostname, port] of cases) {
    const u = new URL(href);
    assert.strictEqual(u.protocol, protocol);
    assert.strictEqual(u.origin, origin);
    assert.strictEqual(u.host, host);
    assert.strictEqual(u.hostname, hostname);
    assert.strictEqual(u.port, port);
  }
}

// Lazy URLContext materialization in util.inspect preserves omitted uint32(-1) sentinels.
{
  const u = new URL('https://example.com/path');
  const hidden = util.inspect(u, { showHidden: true });
  assert.match(hidden, /Symbol\(context\): URLContext/);
  assert.match(hidden, /search_start: 4294967295/);
  assert.match(hidden, /hash_start: 4294967295/);
  assert.match(hidden, /port: 4294967295/);
}

// URL and URLSearchParams remain non-cloneable with no leaked own properties.
{
  const u = new URL('https://example.com/path?a=1');
  assert.deepStrictEqual(Object.keys(u), []);
  assert.deepStrictEqual(Reflect.ownKeys(u), []);
  assert.deepStrictEqual(Object.keys(u.searchParams), []);
  assert.deepStrictEqual(Reflect.ownKeys(u.searchParams), []);
  assert.throws(() => structuredClone(u), { name: 'DataCloneError' });
  assert.throws(() => structuredClone(u.searchParams), { name: 'DataCloneError' });
}

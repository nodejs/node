// Flags: --expose-internals --no-warnings
'use strict';

// The parser reuses strings for common header names. Header names must still be
// reported exactly as they were received.

require('../common');
const assert = require('assert');
const { HTTPParser } = require('internal/http/common');

const kOnHeadersComplete = HTTPParser.kOnHeadersComplete | 0;

function parse(names, split = false) {
  const parser = new HTTPParser();
  parser.initialize(HTTPParser.REQUEST, {});
  let headers;
  parser[kOnHeadersComplete] = (major, minor, h) => {
    headers = h;
    return 0;
  };
  const request = Buffer.from(
    `GET / HTTP/1.1\r\n${names.map((name) => `${name}: x\r\n`).join('')}\r\n`);
  if (split) {
    for (const byte of request) parser.execute(Buffer.of(byte));
  } else {
    parser.execute(request);
  }
  return headers.filter((_, i) => i % 2 === 0);
}

const common = [
  'Host', 'TE', 'Accept', 'User-Agent', 'Cookie', 'X-Forwarded-For',
  'Sec-CH-UA-Platform', 'Access-Control-Request-Headers',
];

const names = [];
for (const name of common) {
  names.push(
    name,
    name.toLowerCase(),
    name.toUpperCase(),
    // Same length, first, middle and last character, but another name.
    name[0] + (name.length > 3 ? '!' : '') + name.slice(name.length > 3 ? 2 : 1),
    // Prefix, and a longer name.
    name.slice(0, -1),
    `${name}s`,
    // Not the same character as in the common name.
    name.replace('-', '_'),
  );
}
names.push('x', 'a'.repeat(32), 'b'.repeat(33), 'c'.repeat(300));

// More than once, to cover both creating and reusing the strings.
for (let i = 0; i < 2; i++) {
  for (const name of names) {
    assert.deepStrictEqual(parse([name]), [name]);
    assert.deepStrictEqual(parse([name], true), [name]);
  }
}
assert.deepStrictEqual(parse(names.slice(0, 30)), names.slice(0, 30));

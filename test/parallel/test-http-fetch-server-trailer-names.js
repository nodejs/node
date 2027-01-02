// Flags: --expose-internals
'use strict';

const common = require('../common');
if (!common.hasHttpServe) common.skip('missing Fetch Server API');

const assert = require('assert');
const {
  filterTrailers,
  isProhibitedTrailerName,
} = require('internal/http/serve/headers');

const prohibited = [
  'content-length', 'transfer-encoding', 'trailer',
  'connection', 'keep-alive', 'proxy-connection', 'te', 'upgrade',
  'host',
  'authorization', 'proxy-authorization', 'www-authenticate',
  'proxy-authenticate', 'cookie', 'set-cookie',
  'cache-control', 'expect', 'max-forwards', 'pragma', 'range', 'if-match',
  'if-none-match', 'if-modified-since', 'if-unmodified-since', 'if-range',
  'age', 'expires', 'date', 'location', 'retry-after', 'vary',
  'content-encoding', 'content-type', 'content-range',
];

const capitalize = (name) => name.replace(/(^|-)([a-z])/g,
                                          (m, dash, c) => dash + c.toUpperCase());

for (const name of prohibited) {
  assert.strictEqual(isProhibitedTrailerName(name), true, name);
  assert.strictEqual(isProhibitedTrailerName(name.toUpperCase()), true, name);
  assert.strictEqual(isProhibitedTrailerName(capitalize(name)), true, name);
  // Same length, one character different.
  const changed = `${name.slice(0, -1)}${name.endsWith('x') ? 'y' : 'x'}`;
  assert.strictEqual(isProhibitedTrailerName(changed), false, changed);
  // A prefix or an extension of a prohibited name is allowed.
  assert.strictEqual(isProhibitedTrailerName(name.slice(0, -1)),
                     prohibited.includes(name.slice(0, -1)), name);
  assert.strictEqual(isProhibitedTrailerName(`${name}s`),
                     prohibited.includes(`${name}s`), name);
}

for (const name of ['', 'x', 'x-checksum', 'grpc-status', 'Grpc-Message',
                    'Server-Timing', 'Content-MD5', 'x'.repeat(100),
                    // Only ASCII letters fold. CR is not '-' with bit 5 set.
                    'content\rtype', 'T\u0145', 'dat\u00c5']) {
  assert.strictEqual(isProhibitedTrailerName(name), false, JSON.stringify(name));
}

assert.deepStrictEqual(filterTrailers([
  ['X-Checksum', 'a'], ['Content-Length', '1'], ['SET-COOKIE', 'b'],
  ['grpc-status', '0'], ['Date', 'c'],
]), [['X-Checksum', 'a'], ['grpc-status', '0']]);

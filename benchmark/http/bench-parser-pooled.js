'use strict';

// Measures the whole life cycle of a pooled parser, as used for a connection
// that handles a single request: take it from the pool, initialize it, parse
// the request, and return it to the pool.

const common = require('../common.js');

const bench = common.createBenchmark(main, {
  type: ['simple', 'large-header', 'chunked-body'],
  n: [1e5],
}, {
  flags: ['--expose-internals', '--no-warnings'],
});

function getReads(type) {
  switch (type) {
    case 'simple':
      return ['GET / HTTP/1.1\r\nHost: localhost\r\n\r\n'];
    case 'large-header':
      // Too large for the string storage of the parser when it is split over
      // multiple reads.
      return [
        `GET / HTTP/1.1\r\nHost: localhost\r\nX-Large: ${'a'.repeat(5000)}`,
        `${'b'.repeat(5000)}\r\n\r\n`,
      ];
    case 'chunked-body':
      // Multiple chunks in a single read are joined in a buffer.
      return [
        'POST / HTTP/1.1\r\nHost: localhost\r\n' +
        'Transfer-Encoding: chunked\r\n\r\n' +
        `400\r\n${'x'.repeat(1024)}\r\n`.repeat(4) +
        '0\r\n\r\n',
      ];
    default:
      throw new Error(`Unknown type: ${type}`);
  }
}

function main({ type, n }) {
  const { freeParser, HTTPParser, parsers } = require('internal/http/common');
  const REQUEST = HTTPParser.REQUEST;
  const kOnHeaders = HTTPParser.kOnHeaders | 0;
  const kOnHeadersComplete = HTTPParser.kOnHeadersComplete | 0;
  const kOnBody = HTTPParser.kOnBody | 0;
  const kOnMessageComplete = HTTPParser.kOnMessageComplete | 0;
  const kMaxHeaderPairs = 2000;

  const reads = getReads(type).map((read) => Buffer.from(read));
  const resource = {};
  let completed = 0;

  // The pool is LIFO, so this parser is reused for every iteration. Replace the
  // callbacks, because the default ones need a socket.
  const pooled = parsers.alloc();
  pooled[kOnHeaders] = function() {};
  pooled[kOnHeadersComplete] = function() {};
  pooled[kOnBody] = function() {};
  pooled[kOnMessageComplete] = function() { completed++; };
  pooled.initialize(REQUEST, resource, 0, 0, undefined, kMaxHeaderPairs);
  freeParser(pooled, null, null);

  bench.start();
  for (let i = 0; i < n; i++) {
    const parser = parsers.alloc();
    parser.initialize(REQUEST, resource, 0, 0, undefined, kMaxHeaderPairs);
    for (let j = 0; j < reads.length; j++)
      parser.execute(reads[j]);
    freeParser(parser, null, null);
  }
  bench.end(n);

  if (completed !== n)
    throw new Error(`Expected ${n} completed requests, got ${completed}`);
}

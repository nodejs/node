'use strict';

const common = require('../common.js');
const assert = require('node:assert');
const { ServerResponse } = require('node:http');

const bench = common.createBenchmark(main, {
  n: [2e5],
  remove: [1, 0],
});

// Typical middleware response headers (for example, Express with helmet),
// where a default header is set early and removed before serialization.
const defaultHeaders = [
  ['Content-Security-Policy', "default-src 'self';base-uri 'self';font-src 'self' https: data:"],
  ['Cross-Origin-Opener-Policy', 'same-origin'],
  ['Cross-Origin-Resource-Policy', 'same-origin'],
  ['Origin-Agent-Cluster', '?1'],
  ['Referrer-Policy', 'no-referrer'],
  ['Strict-Transport-Security', 'max-age=31536000; includeSubDomains'],
  ['X-Content-Type-Options', 'nosniff'],
  ['X-DNS-Prefetch-Control', 'off'],
  ['X-Download-Options', 'noopen'],
  ['X-Frame-Options', 'SAMEORIGIN'],
  ['X-Permitted-Cross-Domain-Policies', 'none'],
  ['X-XSS-Protection', '0'],
];

function main({ n, remove }) {
  const req = {
    method: 'GET',
    httpVersionMajor: 1,
    httpVersionMinor: 1,
    headers: {},
  };
  let len = 0;

  bench.start();
  for (let i = 0; i < n; i++) {
    const res = new ServerResponse(req);
    res.setHeader('X-Powered-By', 'Express');
    for (let j = 0; j < defaultHeaders.length; j++) {
      res.setHeader(defaultHeaders[j][0], defaultHeaders[j][1]);
    }
    if (remove) {
      res.removeHeader('X-Powered-By');
    }
    res.setHeader('Content-Type', 'text/plain; charset=utf-8');
    res.setHeader('Content-Length', '2');
    res.writeHead(200);
    len += res._header.length;
  }
  bench.end(n);

  assert.ok(len > 0);
}

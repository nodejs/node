// Flags: --allow-natives-syntax --expose-internals
'use strict';

require('../common');
const assert = require('node:assert');
const http = require('node:http');
const { kOutHeaders } = require('internal/http');

function createResponse() {
  return new http.ServerResponse({
    method: 'GET',
    httpVersionMajor: 1,
    httpVersionMinor: 1,
    headers: {},
  });
}

// Finish V8 in-object slack tracking on OutgoingHeaders with 1-header responses
// (worst case for startup health checks) so fast-property assertions test the
// steady-state fast limit.
for (let i = 0; i < 20; i++) {
  const res = createResponse();
  res.setHeader('Content-Type', 'text/plain');
}

// Up to kMaxFastHeaders (15) remaining headers stay in V8 fast mode after
// removeHeader(), whether removing the first, middle, or last header.
for (const total of [2, 13, 16]) {
  for (const removeIdx of [0, Math.floor(total / 2), total - 1]) {
    const res = createResponse();
    for (let i = 0; i < total; i++) {
      res.setHeader(`X-Header-${i}`, String(i));
    }
    res.removeHeader(`X-Header-${removeIdx}`);
    const headers = res[kOutHeaders];
    assert.strictEqual(Object.getPrototypeOf(Object.getPrototypeOf(headers)), null);
    assert.strictEqual(eval('%HasFastProperties(headers)'), true);
  }
}

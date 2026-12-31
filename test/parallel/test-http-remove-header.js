'use strict';

const common = require('../common');
const assert = require('node:assert');
const http = require('node:http');

function createResponse() {
  return new http.ServerResponse({
    method: 'GET',
    httpVersionMajor: 1,
    httpVersionMinor: 1,
    headers: {},
  });
}

// Header order preservation and re-insertion at the end.
{
  const res = createResponse();
  res.setHeader('X-First', '1');
  res.setHeader('X-Second', '2');
  res.setHeader('X-Third', '3');

  res.removeHeader('x-second');
  assert.strictEqual(res.hasHeader('X-Second'), false);
  assert.strictEqual(res.getHeader('X-Second'), undefined);
  assert.deepStrictEqual(res.getHeaderNames(), ['x-first', 'x-third']);
  assert.deepStrictEqual(res.getRawHeaderNames(), ['X-First', 'X-Third']);
  assert.deepStrictEqual(res.getHeaders(), {
    '__proto__': null,
    'x-first': '1',
    'x-third': '3',
  });

  // Re-setting a removed header appends it at the end, matching `delete`.
  res.setHeader('X-Second', '2b');
  assert.deepStrictEqual(res.getHeaderNames(), ['x-first', 'x-third', 'x-second']);
  assert.deepStrictEqual(res.getRawHeaderNames(), ['X-First', 'X-Third', 'X-Second']);

  // Removing the first, last, and only remaining headers.
  res.removeHeader('X-FIRST');
  assert.deepStrictEqual(res.getHeaderNames(), ['x-third', 'x-second']);
  res.removeHeader('X-Second');
  assert.deepStrictEqual(res.getHeaderNames(), ['x-third']);
  res.removeHeader('x-third');
  assert.deepStrictEqual(res.getHeaderNames(), []);
  assert.deepStrictEqual(res.getHeaders(), { __proto__: null });
}

// Removing a non-existent header is a no-op before and after setHeader().
{
  const res = createResponse();
  res.removeHeader('X-Missing');
  assert.deepStrictEqual(res.getHeaderNames(), []);

  res.setHeader('X-Present', 'yes');
  res.removeHeader('X-Missing');
  res.removeHeader('__proto__');
  res.removeHeader('constructor');
  res.removeHeader('toString');
  assert.deepStrictEqual(res.getHeaderNames(), ['x-present']);
  assert.strictEqual(res.getHeader('X-Present'), 'yes');
}

// Prototype-adjacent and numeric header names do not pollute prototypes
// and preserve JS property enumeration order.
{
  const res = createResponse();
  res.setHeader('__proto__', 'p');
  res.setHeader('constructor', 'c');
  res.setHeader('toString', 't');
  res.setHeader('1', 'one');
  res.setHeader('0', 'zero');
  res.setHeader('X-Keep', 'k');

  res.removeHeader('constructor');
  res.removeHeader('0');
  assert.strictEqual(res.hasHeader('constructor'), false);
  assert.strictEqual(res.hasHeader('0'), false);
  assert.strictEqual(res.getHeader('__proto__'), 'p');
  assert.strictEqual(res.getHeader('toString'), 't');
  assert.strictEqual(res.getHeader('1'), 'one');
  assert.strictEqual(res.getHeader('X-Keep'), 'k');
  assert.deepStrictEqual(
    res.getHeaderNames(),
    ['1', '__proto__', 'tostring', 'x-keep'],
  );

  const headersObj = res.getHeaders();
  assert.strictEqual(Object.getPrototypeOf(headersObj), null);
  assert.strictEqual(Object.getOwnPropertyDescriptor(headersObj, '__proto__').value, 'p');

  res.removeHeader('__proto__');
  assert.strictEqual(res.hasHeader('__proto__'), false);
  assert.deepStrictEqual(res.getHeaderNames(), ['1', 'tostring', 'x-keep']);
}

// appendHeader() interacts cleanly with removeHeader().
{
  const res = createResponse();
  res.setHeader('X-A', '1');
  res.setHeader('X-B', '2');
  res.removeHeader('X-A');
  res.appendHeader('X-B', '3');
  res.appendHeader('X-A', '4');
  assert.deepStrictEqual(res.getHeader('X-B'), ['2', '3']);
  assert.strictEqual(res.getHeader('X-A'), '4');
  assert.deepStrictEqual(res.getHeaderNames(), ['x-b', 'x-a']);
}

// Boundary and large header counts (fast-mode copy vs dictionary fallback).
for (const total of [15, 16, 17, 40]) {
  const res = createResponse();
  const expected = [];
  for (let i = 0; i < total; i++) {
    const name = `X-Header-${i}`;
    res.setHeader(name, String(i));
    expected.push(name.toLowerCase());
  }

  // Remove first, middle, and last.
  const mid = Math.floor(total / 2);
  for (const idx of [0, mid, total - 1]) {
    res.removeHeader(`X-Header-${idx}`);
    expected.splice(expected.indexOf(`x-header-${idx}`), 1);
  }
  assert.deepStrictEqual(res.getHeaderNames(), expected);

  // Remove all remaining headers one by one.
  for (const name of res.getHeaderNames()) {
    res.removeHeader(name);
  }
  assert.deepStrictEqual(res.getHeaderNames(), []);
  assert.deepStrictEqual(res.getHeaders(), { __proto__: null });

  // Adding and removing again after dictionary fallback still works.
  res.setHeader('X-After', 'ok');
  assert.strictEqual(res.getHeader('X-After'), 'ok');
  res.removeHeader('X-After');
  assert.strictEqual(res.hasHeader('X-After'), false);
  assert.deepStrictEqual(res.getHeaderNames(), []);
}

// End-to-end: writeHead() array overrides and 'sendingHeaders' listener.
{
  const server = http.createServer(common.mustCall((req, res) => {
    res.setHeader('X-Powered-By', 'Express');
    res.setHeader('X-Keep', 'keep');
    res.setHeader('X-Override', 'old');
    res.setHeader('X-Remove-Late', 'bye');

    res.removeHeader('X-Powered-By');

    res.on('sendingHeaders', common.mustCall(() => {
      res.removeHeader('X-Remove-Late');
      res.setHeader('X-Added-Late', 'hi');
    }));

    res.writeHead(200, ['X-Override', 'new']);
    res.end('ok');
  }));

  server.listen(0, common.mustCall(() => {
    http.get({ port: server.address().port }, common.mustCall((res) => {
      assert.strictEqual(res.statusCode, 200);
      assert.strictEqual(res.headers['x-powered-by'], undefined);
      assert.strictEqual(res.headers['x-remove-late'], undefined);
      assert.strictEqual(res.headers['x-keep'], 'keep');
      assert.strictEqual(res.headers['x-override'], 'new');
      assert.strictEqual(res.headers['x-added-late'], 'hi');
      res.resume();
      res.on('end', common.mustCall(() => {
        server.close();
      }));
    }));
  }));
}

// Re-entrant removeHeader() and late setHeader() during statusMessage coercion
// in writeHead().
{
  const res = createResponse();
  res.setHeader('X-Keep', '1');
  res.setHeader('X-Drop', '2');
  res.statusMessage = {
    toString() {
      res.removeHeader('X-Drop');
      return 'Custom OK';
    },
  };
  res.writeHead(200);
  assert.match(res._header, /^HTTP\/1\.1 200 Custom OK\r\n/);
  assert.match(res._header, /\r\nX-Keep: 1\r\n/);
  assert.doesNotMatch(res._header, /X-Drop/i);
  assert.doesNotMatch(res._header, /\r\nx-keep: X-Keep\r\n/);

  const resLate = createResponse();
  resLate.on('sendingHeaders', common.mustCall());
  resLate.statusMessage = {
    toString() {
      resLate.setHeader('X-Late', 'added');
      return 'Late OK';
    },
  };
  resLate.writeHead(200);
  assert.match(resLate._header, /^HTTP\/1\.1 200 Late OK\r\n/);
  assert.match(resLate._header, /\r\nX-Late: added\r\n/);
}

// Re-entrant removeHeader() from a header value's toString() during
// _storeHeader() serialization omits unvisited removed headers.
{
  const res = createResponse();
  res.setHeader('X-First', {
    toString() {
      res.removeHeader('X-Second');
      return '1';
    },
  });
  res.setHeader('X-Second', 'secret');
  res.setHeader('X-Third', '3');
  res.writeHead(200);
  assert.strictEqual(res.hasHeader('X-Second'), false);
  assert.match(res._header, /\r\nX-First: 1\r\n/);
  assert.match(res._header, /\r\nX-Third: 3\r\n/);
  assert.doesNotMatch(res._header, /X-Second/i);
}

// Re-entrant removeHeader() during custom Array.prototype.slice() in setHeader().
{
  const res = createResponse();
  res.setHeader('X-Sibling', 'gone');
  class ReentrantArray extends Array {
    slice() {
      res.removeHeader('X-Sibling');
      return ['a', 'b'];
    }
  }
  const value = new ReentrantArray('a', 'b');
  res.setHeader('X-Added', value);
  assert.strictEqual(res.hasHeader('X-Sibling'), false);
  assert.deepStrictEqual(res.getHeader('X-Added'), ['a', 'b']);
}

// Wrapping OutgoingMessage.prototype._storeHeader() and calling removeHeader()
// before forwarding the original arguments, plus headerless writeHead(200)
// forwarding `undefined` and unconstructed ServerResponse.prototype receivers.
{
  const originalStoreHeader = http.OutgoingMessage.prototype._storeHeader;
  const seenHeadersArgs = [];
  http.OutgoingMessage.prototype._storeHeader = function(firstLine, headers) {
    seenHeadersArgs.push(headers);
    if (headers && this.hasHeader?.('X-Secret')) {
      this.removeHeader('X-Secret');
      this.setHeader('X-Wrapper', 'added');
    }
    return originalStoreHeader.call(this, firstLine, headers);
  };

  try {
    const res = createResponse();
    res.setHeader('X-Keep', '1');
    res.setHeader('X-Secret', 'drop-me');
    res.writeHead(200);
    assert.match(res._header, /\r\nX-Keep: 1\r\n/);
    assert.match(res._header, /\r\nX-Wrapper: added\r\n/);
    assert.doesNotMatch(res._header, /X-Secret/i);
    assert.doesNotMatch(res._header, /\r\nx-keep: X-Keep\r\n/);

    const emptyRes = createResponse();
    seenHeadersArgs.length = 0;
    emptyRes.writeHead(200);
    assert.strictEqual(seenHeadersArgs.length, 1);
    assert.strictEqual(seenHeadersArgs[0], undefined);
  } finally {
    http.OutgoingMessage.prototype._storeHeader = originalStoreHeader;
  }

  const mockRes = { __proto__: http.ServerResponse.prototype };
  mockRes.writeHead(200, { 'Content-Type': 'text/plain' });
  assert.match(mockRes._header, /\r\nContent-Type: text\/plain\r\n/);
}

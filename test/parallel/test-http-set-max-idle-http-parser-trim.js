// Flags: --expose-internals --no-warnings
'use strict';

// Lowering the maximum number of idle HTTP parsers closes the excess ones, and
// closing a pooled parser does not emit a second async_hooks destroy event.

const common = require('../common');
const assert = require('assert');
const { createHook } = require('async_hooks');
const http = require('http');
const { freeParser, HTTPParser, parsers } = require('internal/http/common');

const inited = [];
const destroyed = [];
createHook({
  init(id, type) {
    if (type === 'HTTPINCOMINGMESSAGE') inited.push(id);
  },
  destroy(id) { destroyed.push(id); },
}).enable();

const COUNT = 10;
const active = Array.from({ length: COUNT }, () => parsers.alloc());
for (const parser of active) {
  parser.initialize(HTTPParser.REQUEST, {});
  freeParser(parser);
}
assert.strictEqual(parsers.size, COUNT);
assert.strictEqual(inited.length, COUNT);

http.setMaxIdleHTTPParsers(3);
// Closing is deferred, because a pooled parser may still be on the stack.
assert.strictEqual(parsers.size, COUNT);

setImmediate(common.mustCall(() => {
  assert.strictEqual(parsers.size, 3);

  // The remaining parsers are usable.
  const parser = parsers.alloc();
  parser.initialize(HTTPParser.REQUEST, {});
  freeParser(parser);
  assert.strictEqual(parsers.size, 3);

  // Raising the maximum again before the excess is closed keeps the parsers.
  http.setMaxIdleHTTPParsers(1);
  http.setMaxIdleHTTPParsers(5);
  setImmediate(common.mustCall(() => {
    assert.strictEqual(parsers.size, 3);
    setImmediate(common.mustCall(() => {
      assert(!destroyed.includes(-1));
      for (const id of inited)
        assert.strictEqual(destroyed.filter((i) => i === id).length, 1);
    }));
  }));
}));

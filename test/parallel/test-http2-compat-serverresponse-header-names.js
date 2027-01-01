'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

// Response headers don't inherit anything, and names that exist on
// Object.prototype can be used like any other name.

const names = ['constructor', 'tostring', '__proto__', 'hasownproperty'];

const server = http2.createServer(common.mustCall((req, res) => {
  assert.deepStrictEqual(res.getHeaders(), { __proto__: null });
  for (const name of names) {
    assert.strictEqual(res.hasHeader(name), false);
    assert.strictEqual(res.getHeader(name), undefined);
    res.setHeader(name, `value of ${name}`);
  }
  assert.deepStrictEqual(res.getHeaderNames(), names);

  res.removeHeader('constructor');
  assert.strictEqual(res.hasHeader('constructor'), false);
  assert.strictEqual(res.getHeader('constructor'), undefined);
  res.end();
}));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  const req = client.request();
  req.on('response', common.mustCall((headers) => {
    assert.ok(!Object.hasOwn(headers, 'constructor'));
    for (const name of names.slice(1))
      assert.strictEqual(headers[name], `value of ${name}`);
  }));
  req.on('close', common.mustCall(() => {
    client.close();
    server.close();
  }));
  req.resume();
}));

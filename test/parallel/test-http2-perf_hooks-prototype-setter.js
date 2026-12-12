'use strict';

// Verifies that populating the detail object of http2 performance entries
// does not invoke setters installed on Object.prototype.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const h2 = require('http2');
const { PerformanceObserver } = require('perf_hooks');

// 'id' is deliberately omitted: unrelated JS internals (e.g. timers) assign
// `this.id`, which would trip the setter for reasons unrelated to this test.
const keys = [
  'bytesRead', 'bytesWritten',
  'timeToFirstByte', 'timeToFirstByteSent', 'timeToFirstHeader',
  'framesReceived', 'framesSent', 'maxConcurrentStreams', 'pingRTT',
  'streamAverageDuration', 'streamCount', 'type',
];

const obs = new PerformanceObserver(common.mustCallAtLeast((items) => {
  for (const entry of items.getEntries()) {
    assert.strictEqual(entry.entryType, 'http2');
    const { detail } = entry;
    if (entry.name === 'Http2Session') {
      assert(Object.hasOwn(detail, 'type'));
      assert(Object.hasOwn(detail, 'streamCount'));
      assert.strictEqual(typeof detail.streamCount, 'number');
    } else {
      assert.strictEqual(entry.name, 'Http2Stream');
      assert(Object.hasOwn(detail, 'timeToFirstByte'));
      assert.strictEqual(typeof detail.timeToFirstByte, 'number');
    }
    assert(Object.hasOwn(detail, 'bytesRead'));
    assert(Object.hasOwn(detail, 'bytesWritten'));
  }
}));
obs.observe({ type: 'http2' });

const server = h2.createServer();
server.on('stream', common.mustCall((stream) => {
  stream.respond();
  stream.end('ok');
}));

server.listen(0, common.mustCall(() => {
  // Install the poisoned accessors only after setup so that unrelated
  // object literals created by http2 internals are not affected.
  for (const key of keys) {
    Object.defineProperty(Object.prototype, key, {
      __proto__: null,
      configurable: true,
      get() { return undefined; },
      set: common.mustNotCall(`${key} setter`),
    });
  }

  const client = h2.connect(`http://localhost:${server.address().port}`);
  const req = client.request();
  req.resume();
  req.on('end', common.mustCall(() => {
    client.close();
    server.close();
  }));
  req.end();
}));

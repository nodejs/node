'use strict';

// Checks the values of the performance entries for http2.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');
const { PerformanceObserver } = require('perf_hooks');

const kDelay = common.platformTimeout(200);
const kStreams = 4;
let pingDuration;
const streams = [];
const sessions = [];

const obs = new PerformanceObserver(common.mustCallAtLeast((list) => {
  for (const { name, detail } of list.getEntries())
    (name === 'Http2Stream' ? streams : sessions).push(detail);
  if (sessions.length < 2 || streams.length < 2 * kStreams) return;
  obs.disconnect();

  for (const detail of streams) {
    for (const name of ['timeToFirstByte', 'timeToFirstByteSent', 'timeToFirstHeader'])
      assert.ok(detail[name] >= 0, `${name}: ${detail[name]}`);
    // All streams have a body in both directions.
    assert.ok(detail.timeToFirstByte > 0);
  }
  for (const detail of sessions) {
    // The first stream was open for at least kDelay, which must be reflected in
    // the average even though it was not the last one. The division by 2
    // tolerates inaccurate timers.
    assert.strictEqual(detail.streamCount, kStreams);
    assert.ok(detail.streamAverageDuration >= kDelay / kStreams / 2,
              `${detail.streamAverageDuration}`);
    // The ping that was not acknowledged does not count.
    assert.strictEqual(detail.pingRTT,
                       detail.type === 'client' ? pingDuration : 0);
  }
}));
obs.observe({ type: 'http2' });

const server = http2.createServer();
server.on('stream', common.mustCall((stream, headers) => {
  stream.resume();
  setTimeout(() => {
    stream.respond();
    stream.end('ok');
  }, headers[':path'] === '/0' ? kDelay : 0);
}, kStreams));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  const request = common.mustCall((i) => {
    if (i === kStreams) {
      client.ping(common.mustSucceed((duration) => {
        pingDuration = duration;
        client.ping(common.mustCall((err) => {
          assert.strictEqual(err.code, 'ERR_HTTP2_PING_CANCEL');
        }));
        client.destroy();
        server.close();
      }));
      return;
    }
    const req = client.request({ ':method': 'POST', ':path': `/${i}` });
    req.resume();
    req.on('close', () => request(i + 1));
    req.end('body');
  }, kStreams + 1);
  request(0);
}));

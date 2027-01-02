'use strict';

// Only streams that the peer has opened, and that are not closed yet, count
// towards the maximum number of concurrent streams.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

// A closed stream on the server with a request body that was not read.
{
  const server = http2.createServer({ settings: { maxConcurrentStreams: 1 } });
  const streams = [];
  server.on('stream', common.mustCall((stream) => {
    streams.push(stream);
    // Prevents that the body is discarded when the stream closes.
    stream.on('readable', () => {});
    stream.respond();
    stream.end('ok');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    const request = common.mustCall((callback) => {
      const req = client.request({ ':method': 'POST' });
      req.on('response', common.mustCall());
      req.on('close', common.mustCall(callback));
      req.resume();
      req.end('body');
    }, 2);

    client.on('remoteSettings', common.mustCall(() => {
      request(common.mustCall(() => {
        assert.strictEqual(streams[0].destroyed, false);
        request(() => {
          client.destroy();
          server.close();
        });
      }));
    }));
  }));
}

// A request of the client does not count towards the limit for pushed streams.
{
  const server = http2.createServer();
  server.on('stream', common.mustCall((stream) => {
    stream.pushStream({ ':path': '/pushed' }, common.mustSucceed((pushed) => {
      pushed.respond();
      pushed.end('pushed');
    }));
    stream.respond();
  }));

  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`, {
      settings: { maxConcurrentStreams: 1 },
    });
    client.on('stream', common.mustCall((pushed) => {
      pushed.resume();
      pushed.on('end', common.mustCall(() => {
        client.destroy();
        server.close();
      }));
    }));
    client.on('localSettings', common.mustCall(() => {
      client.request().resume();
    }));
  }));
}

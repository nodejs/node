'use strict';
const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const http2 = require('http2');

// A server stream whose write is stalled by flow control must not emit an
// error when the peer resets the stream and then closes the connection
// gracefully. The write is cancelled together with the session, like when the
// connection is closed without a prior GOAWAY.

const server = http2.createServer();

let clientStream;

server.on('stream', common.mustCall((stream) => {
  stream.on('error', common.mustNotCall());
  stream.on('close', common.mustCall());
  stream.resume();
  stream.once('data', common.mustCall(() => {
    // The client advertised a zero stream window, so this write is queued.
    stream.write(Buffer.alloc(1));
    process.nextTick(() => clientStream.destroy());
  }));
}));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`, {
    settings: { initialWindowSize: 0 },
  });
  clientStream = client.request({ ':method': 'POST' });
  clientStream.on('close', common.mustCall(() => {
    client.close();
    server.close();
  }));
  clientStream.resume();
  clientStream.write(Buffer.alloc(1));
}));

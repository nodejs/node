'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

// Body data that is still buffered in the stream when it is torn down after
// END_STREAM never reaches the compat request. Such a request must be
// destroyed rather than emit 'end' for a body that is cut short.

const assert = require('assert');
const http2 = require('http2');
const net = require('net');
const { pipeline, Writable } = require('stream');
const {
  DataFrame,
  HeadersFrame,
  RstStreamFrame,
  SettingsFrame,
  kClientMagic,
  kFakeRequestHeaders,
} = require('../common/http2');

const {
  NGHTTP2_NO_ERROR,
  NGHTTP2_CANCEL,
  NGHTTP2_INTERNAL_ERROR,
} = http2.constants;

// Use `:method: POST`, the indexed HPACK field 0x83, in place of GET.
const headers = Buffer.concat([
  Buffer.from([0x83]),
  kFakeRequestHeaders.subarray(1),
]);
const chunk = Buffer.from('chunk');

class Http2ServerRequest extends http2.Http2ServerRequest {
  constructor(stream, headers, options, rawHeaders) {
    super(stream, headers, { highWaterMark: chunk.length }, rawHeaders);
  }
}

function reset(code) {
  return (socket) => socket.write(new RstStreamFrame(1, code).data);
}

function disconnect(socket) {
  socket.end();
}

// Opens a request with one chunk of body. The handler is given a function
// that writes the frames passed to it and then aborts the stream.
function test(abort, handler) {
  let socket;
  const server = http2.createServer({ Http2ServerRequest });
  server.on('request', common.mustCall((req, res) => {
    res.on('close', common.mustCall(() => {
      socket.destroy();
      server.close();
    }));
    handler(req, (...frames) => {
      for (const frame of frames)
        socket.write(frame.data);
      abort(socket);
    });
  }));

  server.listen(0, common.mustCall(() => {
    socket = net.connect(server.address().port);
    socket.resume();
    socket.write(Buffer.concat([
      kClientMagic,
      new SettingsFrame().data,
      new HeadersFrame(1, headers).data,
      new DataFrame(1, chunk).data,
    ]));
  }));
}

function assertTruncated(req) {
  req.on('end', common.mustNotCall());
  req.on('close', common.mustCall(() => {
    assert.strictEqual(req.destroyed, true);
    assert.strictEqual(req.readableEnded, false);
  }));
}

function createDestination() {
  const dest = new Writable({
    write(chunk, encoding, callback) {
      callback();
    },
  });
  dest.on('finish', common.mustNotCall());
  return dest;
}

for (const abort of [
  reset(NGHTTP2_NO_ERROR),
  reset(NGHTTP2_CANCEL),
  reset(NGHTTP2_INTERNAL_ERROR),
  disconnect,
]) {
  for (const lastFrame of [
    new DataFrame(1, chunk, 0, true),
    // Trailers without any field.
    new HeadersFrame(1, Buffer.alloc(0), 0, true),
  ]) {
    // Nobody reads the body until the stream is closed.
    test(abort, (req, finish) => {
      assertTruncated(req);
      req.on('close', common.mustCall(() => {
        pipeline(req, createDestination(), common.mustCall((err) => {
          assert.strictEqual(err.code, 'ERR_STREAM_PREMATURE_CLOSE');
        }));
      }));
      finish(lastFrame);
    });
  }

  // The remainder of the body arrives while the request is paused.
  test(abort, (req, finish) => {
    assertTruncated(req);
    req.pipe(createDestination());
    req.once('data', common.mustCall(() => {
      req.pause();
      finish(new DataFrame(1, chunk), new DataFrame(1, chunk, 0, true));
    }));
  });

  // A body that was passed to the request in full still ends normally.
  test(abort, (req, finish) => {
    let received = 0;
    req.on('data', (data) => received += data.length);
    req.once('data', common.mustCall(() => {
      finish(new DataFrame(1, chunk, 0, true));
    }));
    req.on('end', common.mustCall(() => {
      assert.strictEqual(received, 2 * chunk.length);
    }));
  });
}

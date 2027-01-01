// Flags: --expose-internals
'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

// Destroying a session while it processes received data defers the close until
// the socket write in flight is done. In between, the socket must still be read
// but its data thrown away, and the GOAWAY is the only frame left to write.
const assert = require('assert');
const http2 = require('http2');
const { Duplex } = require('stream');
const JSStreamSocket = require('internal/js_stream_socket');
const {
  DataFrame,
  Frame,
  HeadersFrame,
  PingFrame,
  SettingsFrame,
  kClientMagic,
  kFakeRequestHeaders,
} = require('../common/http2');

const kSettings = 4;
const kGoaway = 7;

// Holds back the first write, feeds the chunks to the session one read at a
// time, and completes the write as soon as the last chunk has been delivered.
function test({ options, chunks, code, frames, destroySocket }) {
  const output = [];
  let pendingWrite;
  const duplex = new Duplex({
    read() {},
    writev(buffers, callback) {
      if (pendingWrite === undefined) {
        pendingWrite = callback;
        next();
      } else {
        output.push(...buffers.map(({ chunk }) => chunk[3]));
        callback();
      }
    },
  });

  function next() {
    const chunk = chunks.shift();
    setImmediate(common.mustCall(() => {
      duplex.push(chunk);
      assert.strictEqual(duplex.readableLength, 0);
      if (chunks.length > 0)
        next();
    }));
    // The completion reaches the session through an immediate of its own,
    // which runs after the one scheduled above.
    if (chunks.length === 0)
      pendingWrite();
  }

  const socket = new JSStreamSocket(duplex);
  const session = http2.performServerHandshake(socket, options);
  session.on('stream', common.mustCall((stream) => {
    stream.on('error', common.expectsError({ code }));
    stream.respond({}, { waitForTrailers: true });
    stream.end();
  }));
  if (destroySocket)
    session.on('goaway', common.mustCall(() => socket.destroy()));
  session.on('localSettings', common.mustNotCall());
  session.on('error', common.expectsError({ code }));
  session.on('close', common.mustCall(() => {
    assert.deepStrictEqual(output, frames);
  }));

  duplex.push(Buffer.concat([kClientMagic, new SettingsFrame().data]));
}

const request = new HeadersFrame(1, kFakeRequestHeaders).data;
const unsolicitedPingAck = new PingFrame(true).data;
const goaway = Buffer.concat([
  new Frame(8, kGoaway, 0, 0).data,
  Buffer.from([0, 0, 0, 0, 0, 0, 0, http2.constants.NGHTTP2_CANCEL]),
]);

// Well-formed frames that arrive after the destroy are ignored.
test({
  chunks: [request, unsolicitedPingAck, new SettingsFrame(true).data],
  code: 'ERR_HTTP2_ERROR',
  frames: [kGoaway],
});

// Nothing is parsed any more once nghttp2 has reported a fatal error.
test({
  options: { maxSessionInvalidFrames: 0 },
  chunks: [
    Buffer.concat([request, new DataFrame(1, Buffer.alloc(0)).data]),
    Buffer.concat([
      unsolicitedPingAck,
      new Frame(6, kSettings, 0, 0).data,
      Buffer.from([0, 2, 0, 0, 0, 2]),  // SETTINGS_ENABLE_PUSH = 2
    ]),
    Buffer.alloc(1),
  ],
  code: 'ERR_HTTP2_ERROR',
  frames: [kGoaway],
});

// The responses queued on destroyed streams are never written.
for (const destroySocket of [false, true]) {
  test({
    chunks: [request, goaway],
    code: 'ERR_HTTP2_SESSION_ERROR',
    frames: destroySocket ? [] : [kGoaway],
    destroySocket,
  });
}

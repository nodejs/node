'use strict';

// If a stream is destroyed before the peer has sent END_STREAM, then the
// message is incomplete. The stream must not emit 'end' as if it had received
// all of it, so that consumers like pipeline() can tell.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const { once } = require('events');
const http2 = require('http2');
const net = require('net');
const { PassThrough } = require('stream');
const { pipeline } = require('stream/promises');

const { NGHTTP2_CANCEL } = http2.constants;

const actions = {
  'peer closes the connection': ({ peerSocket }) => peerSocket.end(),
  // This is not an error of the session.
  'peer resets the connection after GOAWAY': async ({
    input, output, peerSocket,
  }) => {
    output.session.goaway();
    await once(input.session, 'goaway');
    peerSocket.resetAndDestroy();
  },
  'stream is closed': ({ input }) => input.close(NGHTTP2_CANCEL),
  'stream is destroyed': ({ input }) => input.destroy(),
  'stream times out': ({ input }) => {
    input.setTimeout(1, () => input.close(NGHTTP2_CANCEL));
  },
  'session is destroyed': ({ input }) => input.session.destroy(),
};

async function test(receiver, action, complete) {
  const server = http2.createServer();
  const connected = once(server, 'connection');
  const streamed = once(server, 'stream');
  await once(server.listen(0), 'listening');
  const clientSocket = net.connect(server.address().port);
  const client = http2.connect('http://localhost', {
    createConnection: () => clientSocket,
  });
  const clientStream = client.request({ ':method': 'POST' });
  const [serverSocket] = await connected;
  const [serverStream] = await streamed;
  serverStream.respond();
  await once(clientStream, 'response');

  const onServer = receiver === 'server';
  const input = onServer ? serverStream : clientStream;
  const output = onServer ? clientStream : serverStream;
  const peerSocket = onServer ? clientSocket : serverSocket;
  output.on('error', () => {});

  // The writable side is finished, so 'aborted' is not emitted.
  input.end();
  await once(input, 'finish');
  await once(output.resume(), 'end');

  input.on('end', complete ? common.mustCall() : common.mustNotCall());
  const closed = once(input, 'close');
  const received = pipeline(input, new PassThrough().resume());
  const gotData = once(input, 'data');
  if (complete) {
    output.end('data');
    await received;
  } else {
    output.write('data');
    await gotData;
    await actions[action]({ input, output, peerSocket });
    await assert.rejects(received, { code: 'ERR_STREAM_PREMATURE_CLOSE' });
  }
  await closed;

  client.destroy();
  server.close();
}

(async () => {
  for (const receiver of ['server', 'client']) {
    await test(receiver, undefined, true);
    for (const action of Object.keys(actions))
      await test(receiver, action, false);
  }
})().then(common.mustCall());

'use strict';

// This tests heap snapshot integration of headers that were received in a
// header block which is still waiting for its END_HEADERS flag.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const { validateByRetainingPath } = require('../common/heap');
const h2test = require('../common/http2');
const http2 = require('http2');
const { duplexPair } = require('stream');

const [clientSide, serverSide] = duplexPair();

const server = http2.createServer();
server.on('stream', common.mustNotCall());
server.on('session', common.mustCall((session) => {
  session.on('ping', common.mustCall(() => {
    // Wait until the rest of the chunk, i.e. the HEADERS frame, is parsed.
    setImmediate(common.mustCall(() => {
      validateByRetainingPath('Node / Http2Stream', [
        { edge_name: 'current_headers' },
        { node_name: 'Node / NgHeader' },
        { node_name: 'Node / NgRcBufPointer', edge_name: 'value' },
      ]);
      session.destroy();
    }));
  }));
}));
server.emit('connection', serverSide);

clientSide.resume();
clientSide.write(Buffer.concat([
  h2test.kClientMagic,
  new h2test.SettingsFrame().data,
  new h2test.PingFrame().data,
  // A HEADERS frame with no flags set, so the header block stays open.
  new h2test.Frame(h2test.kFakeRequestHeaders.length, 1, 0, 1).data,
  h2test.kFakeRequestHeaders,
]));

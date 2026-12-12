'use strict';

// The parse error for a malformed request must get its properties as own
// data properties, without running setters for those names found on the
// prototype chain. The error is caused by the remote peer, and a throwing
// setter used to abort the process.

const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

for (const name of ['code', 'reason', 'bytesParsed']) {
  // eslint-disable-next-line accessor-pairs
  Object.defineProperty(Error.prototype, name, {
    __proto__: null,
    set: common.mustNotCall(`setter for ${name}`),
    configurable: true,
  });
}

const server = http.createServer(common.mustNotCall());
server.on('clientError', common.mustCall((err, socket) => {
  assert.ok(Object.hasOwn(err, 'code'));
  assert.strictEqual(err.code, 'HPE_INVALID_METHOD');
  assert.ok(Object.hasOwn(err, 'reason'));
  assert.ok(Object.hasOwn(err, 'bytesParsed'));
  socket.destroy();
  server.close();
}));

server.listen(0, common.mustCall(() => {
  const client = net.connect(server.address().port, () => {
    client.end('GARBAGE / HTTP/1.1\r\n\r\n');
  });
  client.on('error', () => {});
}));

// Flags: --expose-internals
'use strict';

// Options that are larger than what fits into the options buffer must not wrap
// around.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');
const { internalBinding } = require('internal/test/binding');
const { updateOptionsBuffer } = require('internal/http2/util');
const { optionsBuffer } = internalBinding('http2');

const kMaxUint32 = 2 ** 32 - 1;
const names = [
  'maxDeflateDynamicTableSize',
  'maxReservedRemoteStreams',
  'maxSendHeaderBlockLength',
  'peerMaxConcurrentStreams',
  'maxHeaderListPairs',
  'maxOutstandingPings',
  'maxOutstandingSettings',
  'maxSessionMemory',
  'maxSettings',
  'streamResetRate',
  'streamResetBurst',
];

for (const value of [Infinity, 2 ** 32, 2 ** 32 + 5, kMaxUint32]) {
  for (const name of names) {
    optionsBuffer.fill(0);
    updateOptionsBuffer({ [name]: value });
    const index = optionsBuffer.indexOf(kMaxUint32);
    assert.notStrictEqual(index, -1, `${name}: ${value}`);
    assert.strictEqual(optionsBuffer.at(-1), 1 << index);
  }
}

const server = http2.createServer({ maxSessionMemory: Infinity });
server.on('stream', common.mustCall((stream) => {
  stream.respond();
  stream.end();
}));
server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`, {
    peerMaxConcurrentStreams: Infinity,
    maxOutstandingPings: Infinity,
  });
  client.on('connect', common.mustCall(() => {
    client.ping(common.mustSucceed());
  }));
  const req = client.request();
  req.on('response', common.mustCall());
  req.on('close', common.mustCall(() => {
    client.close();
    server.close();
  }));
  req.resume();
}));

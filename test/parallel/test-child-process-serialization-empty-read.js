// Flags: --expose-internals
'use strict';

// The stream layer does not forward zero-length reads to the IPC channel, but
// the message parsers guard against them. Make sure an empty chunk yields no
// messages and does not stop later messages from being parsed.

require('../common');
const assert = require('assert');
const { advanced, json } = require('internal/child_process/serialization');

function encode(serialization, message) {
  let encoded;
  const channel = {
    writeBuffer(req, data) {
      encoded = data;
      return 0;
    },
    writeUtf8String(req, data) {
      encoded = Buffer.from(data);
      return 0;
    },
  };
  serialization.writeChannelMessage(channel, {}, message, undefined);
  return encoded;
}

for (const serialization of [advanced, json]) {
  const channel = {};
  serialization.initMessageChannel(channel);
  const parse = (data) => [...serialization.parseChannelMessages(channel, data)];
  const message = { hello: 'world' };
  const encoded = encode(serialization, message);

  // An empty read yields no messages and leaves nothing buffered.
  assert.deepStrictEqual(parse(Buffer.alloc(0)), []);
  assert.ok(!channel.buffering);

  // A message that arrives after an empty read is still parsed.
  assert.deepStrictEqual(parse(encoded), [message]);
  assert.strictEqual(channel.buffering, false);

  // An empty read in the middle of a split message does not corrupt it.
  assert.deepStrictEqual(parse(encoded.subarray(0, 2)), []);
  assert.strictEqual(channel.buffering, true);
  assert.deepStrictEqual(parse(Buffer.alloc(0)), []);
  assert.strictEqual(channel.buffering, true);
  assert.deepStrictEqual(parse(encoded.subarray(2)), [message]);
  assert.strictEqual(channel.buffering, false);
}

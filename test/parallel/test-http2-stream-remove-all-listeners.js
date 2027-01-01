// Flags: --expose-internals
'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const { duplexPair } = require('stream');
const { kHandle } = require('internal/stream_base_commons');
const { internalBinding } = require('internal/test/binding');
const {
  kSessionPriorityListenerCount,
  kSessionFrameErrorListenerCount,
} = internalBinding('http2');

const client = http2.connect('http://localhost', {
  createConnection: () => duplexPair()[0],
});
const { fields } = client[kHandle];
const req = client.request();
const other = client.request();

for (const [name, index] of [
  ['priority', kSessionPriorityListenerCount],
  ['frameError', kSessionFrameErrorListenerCount],
]) {
  const listener = common.mustNotCall();
  const replacement = common.mustNotCall();
  other.on(name, listener);
  req.on(name, listener);
  req.on('foo', listener);

  // Only an omitted argument clears all events.
  req.removeAllListeners('foo');
  assert.strictEqual(req.listenerCount('foo'), 0);
  req.removeAllListeners(undefined);
  assert.strictEqual(req.listenerCount(name), 1);
  assert.strictEqual(fields[index], 2);
  req.on('foo', listener);
  req.removeAllListeners();
  assert.strictEqual(req.listenerCount('foo'), 0);
  assert.strictEqual(req.listenerCount(name), 0);
  assert.strictEqual(fields[index], 1);

  // A named removal leaves the replacement and the other stream's listener.
  req.once(name, listener);
  req.once('removeListener', common.mustCall(() => req.on(name, replacement)));
  req.removeAllListeners(name);
  assert.deepStrictEqual(req.listeners(name), [replacement]);
  assert.strictEqual(fields[index], 2);
  req.off(name, replacement);
  assert.strictEqual(fields[index], 1);

  // Removing all events also clears listeners added by a removal callback.
  req.on(name, listener);
  req.once('removeListener', common.mustCall(() => req.on(name, replacement)));
  req.removeAllListeners();
  assert.strictEqual(req.listenerCount(name), 0);
  assert.strictEqual(fields[index], 1);

  // The removal takes effect even if its callback throws.
  req.on(name, listener);
  const error = new Error('test');
  req.once('removeListener', () => { throw error; });
  assert.throws(() => req.removeListener(name, listener), error);
  assert.strictEqual(fields[index], 1);

  // EventEmitter removes each listener individually in this case.
  other.once('removeListener', common.mustCall());
  other.removeAllListeners(name);
  assert.strictEqual(fields[index], 0);
}

// Listeners added after destruction no longer belong to the session.
req.on('priority', common.mustNotCall());
req.once('removeListener', common.mustCall(() => {
  req.destroy();
  req.on('priority', common.mustNotCall());
}));
req.removeAllListeners('priority');
assert.strictEqual(fields[kSessionPriorityListenerCount], 0);

client.destroy();

// Flags: --experimental-stream-iter
'use strict';

// share() and shareSync() honor shareProtocol and shareSyncProtocol.

const common = require('../common');
const assert = require('assert');
const {
  share, shareSync, shareProtocol, shareSyncProtocol, Share, SyncShare,
} = require('stream/iter');

for (const [fn, symbol] of [
  [share, shareProtocol],
  [Share.from, shareProtocol],
  [shareSync, shareSyncProtocol],
  [SyncShare.fromSync, shareSyncProtocol],
]) {
  // The method is called with the options as given, before they are
  // validated, and its result is returned.
  for (const options of [undefined, { budget: 1 }, { budget: -1 }, 42]) {
    const result = { custom: true };
    const source = {
      [symbol]: common.mustCall(function(...args) {
        assert.strictEqual(this, source);
        assert.strictEqual(args.length, 1);
        assert.strictEqual(args[0], options);
        return result;
      }),
    };
    assert.strictEqual(fn(source, options), result);
  }

  // Functions carrying the protocol method are accepted too.
  const result = { custom: true };
  const source = () => {};
  source[symbol] = common.mustCall(() => result);
  assert.strictEqual(fn(source), result);

  // The result must be an object.
  for (const bad of [null, undefined, 42, 'str']) {
    assert.throws(() => fn({ [symbol]() { return bad; } }),
                  { name: 'TypeError', code: 'ERR_INVALID_RETURN_VALUE' });
  }

  // Errors thrown by the method propagate.
  const error = new Error('boom');
  assert.throws(() => fn({ [symbol]() { throw error; } }), error);
}

// share() ignores shareSyncProtocol, and shareSync() ignores shareProtocol.
{
  const shared = share({
    [shareSyncProtocol]: common.mustNotCall(),
    *[Symbol.iterator]() { yield 'a'; },
  });
  shared.cancel();
  const syncShared = shareSync({
    [shareProtocol]: common.mustNotCall(),
    *[Symbol.iterator]() { yield 'a'; },
  });
  syncShared.cancel();
}

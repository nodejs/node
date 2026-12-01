// Flags: --experimental-stream-iter
'use strict';

// SyncShare.pull() validates its transforms first: also when the share is
// cancelled, and without registering a consumer.

require('../common');
const assert = require('assert');
const { shareSync } = require('stream/iter');

const invalid = { code: 'ERR_INVALID_ARG_TYPE' };

const cancelled = shareSync(['a']);
cancelled.cancel();
assert.throws(() => cancelled.pull(42), invalid);
assert.throws(() => cancelled.pull((c) => c, {}), invalid);

const sh = shareSync(['a']);
assert.throws(() => sh.pull(42), invalid);
assert.strictEqual(sh.consumerCount, 0);

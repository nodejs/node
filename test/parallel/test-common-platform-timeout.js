'use strict';

const common = require('../common');
const assert = require('assert');

// AIX and IBM i double the timeout in addition to any debug build scaling.
const expected = common.isDebug ? 20000 : 10000;
const originalPlatform = process.platform;
try {
  for (const platform of ['aix', 'os400']) {
    Object.defineProperty(process, 'platform', { value: platform });
    assert.strictEqual(common.platformTimeout(5000), expected, platform);
    assert.strictEqual(common.platformTimeout(5000n), BigInt(expected), platform);
  }
} finally {
  Object.defineProperty(process, 'platform', { value: originalPlatform });
}

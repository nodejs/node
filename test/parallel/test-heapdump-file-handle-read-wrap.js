// Flags: --expose-gc
'use strict';

// Read requests are reused. They must not refer to the last FileHandle that
// used them, because it may be destroyed when a heap snapshot is taken.

const common = require('../common');
const fs = require('fs');
const { getHeapSnapshot } = require('v8');

(async () => {
  const blob = await fs.openAsBlob(__filename);
  await blob.text();
  // Let the read finish, so that the FileHandle can be garbage collected.
  setImmediate(common.mustCall(() => {
    globalThis.gc();
    getHeapSnapshot().resume();
  }));
})().then(common.mustCall());

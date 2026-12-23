// Flags: --expose-gc
'use strict';

// Read requests are reused. They must not refer to the last FileHandle that
// used them, because it may be destroyed when a heap snapshot is taken.

const common = require('../common');
const fs = require('fs');
const { setImmediate: tick } = require('timers/promises');
const { getHeapSnapshot } = require('v8');

async function readBlob() {
  const blob = await fs.openAsBlob(__filename);
  await blob.text();
}

(async () => {
  for (let i = 0; i < 20; i++) await readBlob();
  for (let i = 0; i < 5; i++) {
    await tick();
    globalThis.gc();
  }
  for (let i = 0; i < 1000; i++) Buffer.allocUnsafeSlow(400).fill(0xff);
  // eslint-disable-next-line no-unused-vars
  for await (const chunk of getHeapSnapshot());
})().then(common.mustCall());

// Flags: --no-deprecation
'use strict';

// A filehandle.lock() aborted while its wait is being set up, here from an
// async_hooks init callback for the waiter, must not leave the lock held.

const common = require('../common');
if (common.isAIX || common.isIBMi) common.skip('flock() is not available');

const assert = require('assert');
const { createHook } = require('async_hooks');
const fs = require('fs');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const file = tmpdir.resolve('lock');
fs.writeFileSync(file, '');

(async () => {
  const a = await fs.promises.open(file, 'r+');
  const b = await fs.promises.open(file, 'r+');
  await a.lock();

  const controller = new AbortController();
  const hook = createHook({
    init(asyncId, type) {
      if (type === 'FILELOCKWAITER') controller.abort();
    },
  }).enable();
  await assert.rejects(b.lock({ signal: controller.signal }), { name: 'AbortError' });
  hook.disable();

  // The wait on b was cancelled, so once a releases, a can lock again. If the
  // wait had not been cancelled, b would keep the lock and this would never
  // settle.
  await a.unlock();
  await a.lock();

  await a.close();
  await b.close();
})().then(common.mustCall());

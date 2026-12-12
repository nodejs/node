// Flags: --expose-gc
'use strict';

// Verifies that populating the detail object of gc performance entries
// does not invoke setters installed on Object.prototype.

const common = require('../common');
const assert = require('assert');
const { PerformanceObserver, constants } = require('perf_hooks');

for (const key of ['kind', 'flags']) {
  Object.defineProperty(Object.prototype, key, {
    __proto__: null,
    configurable: true,
    get() { return undefined; },
    set: common.mustNotCall(`${key} setter`),
  });
}

const obs = new PerformanceObserver(common.mustCallAtLeast((list) => {
  const entry = list.getEntries()[0];
  assert.strictEqual(entry.entryType, 'gc');
  const { detail } = entry;
  assert(Object.hasOwn(detail, 'kind'));
  assert(Object.hasOwn(detail, 'flags'));
  assert.strictEqual(typeof detail.kind, 'number');
  assert.strictEqual(typeof detail.flags, 'number');
  assert.strictEqual(detail.kind, constants.NODE_PERFORMANCE_GC_MAJOR);
  obs.disconnect();
}));
obs.observe({ type: 'gc' });

globalThis.gc();
// Keep the event loop alive long enough for the entry to be delivered.
setImmediate(() => {});

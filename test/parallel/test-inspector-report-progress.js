'use strict';
const common = require('../common');

common.skipIfInspectorDisabled();

// With reportProgress, V8 sends progress notifications while it takes a heap
// snapshot, where a same-thread session without asyncDelivery would call into
// JavaScript, so session.post() throws instead.
// Refs: https://github.com/nodejs/node/issues/44634

const assert = require('assert');
const inspector = require('inspector');

const session = new inspector.Session();
session.connect();
for (const method of ['HeapProfiler.takeHeapSnapshot',
                      'HeapProfiler.stopTrackingHeapObjects']) {
  assert.throws(() => session.post(method, { reportProgress: true },
                                   common.mustNotCall()), {
    code: 'ERR_INSPECTOR_ASYNC_DELIVERY_REQUIRED',
    message: `${method} with reportProgress requires asyncDelivery on a ` +
             'same-thread inspector session',
  });
}
session.disconnect();

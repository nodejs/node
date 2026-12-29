'use strict';
const common = require('../common');

common.skipIfInspectorDisabled();

// Disconnecting a same-thread session from its notification listener can
// re-enter the inspector back-end while it still uses the session, so without
// asyncDelivery, session.disconnect() throws there.
// Refs: https://github.com/nodejs/node/pull/68697

const assert = require('assert');
const inspector = require('inspector');

function assertDisconnectThrows(session) {
  assert.throws(() => session.disconnect(), {
    code: 'ERR_INSPECTOR_ASYNC_DELIVERY_REQUIRED',
    message: 'session.disconnect() in a notification listener requires ' +
             'asyncDelivery on a same-thread inspector session',
  });
  setImmediate(() => session.disconnect());
}

function connect(domain) {
  const session = new inspector.Session();
  session.connect();
  session.post(`${domain}.enable`);
  return session;
}

// Heap stats from stopTrackingHeapObjects.
{
  const session = connect('HeapProfiler');
  session.post('HeapProfiler.startTrackingHeapObjects');
  session.once('HeapProfiler.heapStatsUpdate',
               common.mustCall(() => assertDisconnectThrows(session)));
  session.post('HeapProfiler.stopTrackingHeapObjects');
}

// Heap snapshot chunks.
{
  const session = connect('HeapProfiler');
  session.once('HeapProfiler.addHeapSnapshotChunk',
               common.mustCall(() => assertDisconnectThrows(session)));
  session.post('HeapProfiler.takeHeapSnapshot');
}

// A console API call from user code.
{
  const session = connect('Runtime');
  session.once('Runtime.consoleAPICalled',
               common.mustCall(() => assertDisconnectThrows(session)));
  console.error('reentrant-disconnect');
}

'use strict';
const common = require('../common');

common.skipIfInspectorDisabled();

const assert = require('assert');
const inspector = require('inspector');

// Disconnecting or disabling the heap profiler from inside a
// HeapProfiler.heapStatsUpdate listener must not tear down state that V8
// is still using.

function createSession() {
  const session = new inspector.Session();
  session.connect();
  session.post('HeapProfiler.enable');
  session.post('HeapProfiler.startTrackingHeapObjects',
               { trackAllocations: true });
  return session;
}

// Heap stats produced synchronously by stopTrackingHeapObjects().
for (const teardown of [
  (session) => session.disconnect(),
  (session) => session.post('HeapProfiler.disable'),
]) {
  const session = createSession();
  const events = [];
  session.on('inspectorNotification', (event) => events.push(event.method));
  session.once('HeapProfiler.heapStatsUpdate', common.mustCall(() => {
    teardown(session);
  }));

  session.post('HeapProfiler.stopTrackingHeapObjects');

  // Notifications are still delivered before post() returns, in order,
  // and the snapshot taken by the command is not affected by the teardown.
  assert.strictEqual(events[0], 'HeapProfiler.heapStatsUpdate');
  assert(events.includes('HeapProfiler.lastSeenObjectId'));
  assert(events.indexOf('HeapProfiler.heapStatsUpdate') <
         events.indexOf('HeapProfiler.lastSeenObjectId'));
  assert(events.includes('HeapProfiler.addHeapSnapshotChunk'));
  session.disconnect();
}

// Heap stats produced by the periodic tracking timer.
const session = createSession();
const allocations = [];
const interval = setInterval(() => {
  allocations.length = 0;
  allocations.push(...Array.from({ length: 1000 }, (_, i) => ({ i })));
}, 10);

session.once('HeapProfiler.heapStatsUpdate', common.mustCall((event) => {
  clearInterval(interval);
  allocations.length = 0;
  session.disconnect();
  assert(Array.isArray(event.params.statsUpdate));

  // Allocation tracking is isolate-wide. Start the next session only after
  // disconnecting the first, then disable the profiler from its timer listener.
  const disableSession = createSession();
  const disableAllocations = [];
  const disableInterval = setInterval(() => {
    disableAllocations.length = 0;
    disableAllocations.push(...Array.from({ length: 1000 }, (_, i) => ({ i })));
  }, 10);

  disableSession.once('HeapProfiler.heapStatsUpdate', common.mustCall((event) => {
    clearInterval(disableInterval);
    disableAllocations.length = 0;
    disableSession.post('HeapProfiler.disable');
    assert(Array.isArray(event.params.statsUpdate));
    disableSession.disconnect();
  }));
}));

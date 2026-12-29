'use strict';
const common = require('../common');

common.skipIfInspectorDisabled();

// With `asyncDelivery: true`, a listener runs only after V8 has returned, so
// it can disconnect the session or disable an agent without freeing state
// that V8 is still using.

const assert = require('assert');
const inspector = require('inspector');

function connect() {
  const session = new inspector.Session({ asyncDelivery: true });
  session.connect();
  return session;
}

// Responses and notifications are delivered after post() returns.
{
  const session = connect();
  let called = false;
  session.post('Runtime.evaluate', { expression: '1 + 1' },
               common.mustSucceed(({ result }) => {
                 assert.strictEqual(result.value, 2);
                 called = true;
                 session.disconnect();
               }));
  assert.strictEqual(called, false);
}

const teardowns = [
  (session) => session.disconnect(),
  (session) => {
    session.post('HeapProfiler.disable');
    session.disconnect();
  },
];

for (const teardown of teardowns) {
  // Heap stats produced by stopTrackingHeapObjects.
  {
    const session = connect();
    session.post('HeapProfiler.enable');
    session.post('HeapProfiler.startTrackingHeapObjects');
    session.once('HeapProfiler.heapStatsUpdate',
                 common.mustCall(() => teardown(session)));
    session.post('HeapProfiler.stopTrackingHeapObjects');
  }

  // Heap snapshot chunks.
  {
    const session = connect();
    session.post('HeapProfiler.enable');
    session.once('HeapProfiler.addHeapSnapshotChunk',
                 common.mustCall(() => teardown(session)));
    session.post('HeapProfiler.takeHeapSnapshot');
  }

  // Heap snapshot progress.
  {
    const session = connect();
    session.post('HeapProfiler.enable');
    session.once('HeapProfiler.reportHeapSnapshotProgress',
                 common.mustCall(() => teardown(session)));
    session.post('HeapProfiler.takeHeapSnapshot', { reportProgress: true });
  }
}

// reportProgress calls into the session while V8 takes the snapshot.
// Refs: https://github.com/nodejs/node/issues/44634
{
  const session = connect();
  session.post('HeapProfiler.enable');
  session.post('HeapProfiler.takeHeapSnapshot', { reportProgress: true },
               common.mustSucceed(() => session.disconnect()));
}

// A console API call from user code, outside of any post().
{
  const session = connect();
  session.post('Runtime.enable');
  session.once('Runtime.consoleAPICalled', common.mustCall((event) => {
    assert.strictEqual(event.params.args[0].value, 'async-delivery');
    session.disconnect();
  }));
  console.error('async-delivery');
}

assert.throws(() => new inspector.Session({ asyncDelivery: 1 }), {
  code: 'ERR_INVALID_ARG_TYPE',
});

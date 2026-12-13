'use strict';

// Regression test for https://github.com/nodejs/node/issues/68110:
// pipeTo() must write and wait for any chunk already delivered to its
// pending read request before performing the shutdown action or finalizing.

const common = require('../common');
const assert = require('assert');
const { setImmediate: tick } = require('timers/promises');
const { ReadableStream, WritableStream } = require('stream/web');

async function testAbortListenerEnqueuesChunk() {
  const log = [];
  const ac = new AbortController();
  let rc;
  const rs = new ReadableStream({
    start(c) { rc = c; },
    cancel: common.mustCall((r) => { log.push(`source cancel(${r})`); }),
  });
  const ws = new WritableStream({
    write: common.mustCall((chunk) => { log.push(`sink write(${chunk})`); }),
  });

  const pipe = rs.pipeTo(ws, { signal: ac.signal, preventAbort: true })
    .then(common.mustNotCall(), (e) => { log.push(`pipeTo rejected(${e})`); });

  ac.signal.addEventListener('abort', common.mustCall(() => {
    rc.enqueue('late');
  }));

  await tick();
  ac.abort('A');
  await pipe;

  assert.deepStrictEqual(log, [
    'sink write(late)',
    'source cancel(A)',
    'pipeTo rejected(A)',
  ]);
}

async function testAbortListenerEnqueuesChunkAsyncWrite() {
  const log = [];
  const ac = new AbortController();
  let rc;
  const { promise: writeGate, resolve: finishWrite } = Promise.withResolvers();
  const rs = new ReadableStream({
    start(c) { rc = c; },
    cancel: common.mustCall((r) => { log.push(`source cancel(${r})`); }),
  });
  const ws = new WritableStream({
    write: common.mustCall((chunk) => {
      log.push(`sink write(${chunk})`);
      return writeGate;
    }),
  });

  const pipe = rs.pipeTo(ws, { signal: ac.signal, preventAbort: true })
    .then(common.mustNotCall(), (e) => { log.push(`pipeTo rejected(${e})`); });

  ac.signal.addEventListener('abort', common.mustCall(() => {
    rc.enqueue('late');
  }));

  await tick();
  ac.abort('A');
  await tick();
  assert.deepStrictEqual(log, ['sink write(late)']);

  log.push('sink write settled');
  finishWrite();
  await pipe;

  assert.deepStrictEqual(log, [
    'sink write(late)',
    'sink write settled',
    'source cancel(A)',
    'pipeTo rejected(A)',
  ]);
}

async function testAbortListenerEnqueuesChunkDefaultOptions() {
  const log = [];
  const ac = new AbortController();
  let rc;
  const rs = new ReadableStream({
    start(c) { rc = c; },
    cancel: common.mustCall((r) => { log.push(`source cancel(${r})`); }),
  });
  const ws = new WritableStream({
    write: common.mustCall((chunk) => { log.push(`sink write(${chunk})`); }),
    abort: common.mustCall((r) => { log.push(`sink abort(${r})`); }),
  });

  const pipe = rs.pipeTo(ws, { signal: ac.signal })
    .then(common.mustNotCall(), (e) => { log.push(`pipeTo rejected(${e})`); });

  ac.signal.addEventListener('abort', common.mustCall(() => {
    rc.enqueue('late');
  }));

  await tick();
  ac.abort('A');
  await pipe;

  assert.deepStrictEqual(log, [
    'sink write(late)',
    'sink abort(A)',
    'source cancel(A)',
    'pipeTo rejected(A)',
  ]);
}

async function testAbortListenerEnqueuesUndefinedChunk() {
  const log = [];
  const ac = new AbortController();
  let rc;
  const rs = new ReadableStream({
    start(c) { rc = c; },
    cancel: common.mustCall((r) => { log.push(`source cancel(${r})`); }),
  });
  const ws = new WritableStream({
    write: common.mustCall((chunk) => { log.push(`sink write(${chunk})`); }),
  });

  const pipe = rs.pipeTo(ws, { signal: ac.signal, preventAbort: true })
    .then(common.mustNotCall(), (e) => { log.push(`pipeTo rejected(${e})`); });

  ac.signal.addEventListener('abort', common.mustCall(() => {
    rc.enqueue(undefined);
  }));

  await tick();
  ac.abort('A');
  await pipe;

  assert.deepStrictEqual(log, [
    'sink write(undefined)',
    'source cancel(A)',
    'pipeTo rejected(A)',
  ]);
}

async function testEnqueueBeforeAbortAsyncWrite() {
  const log = [];
  const ac = new AbortController();
  let rc;
  const { promise: writeGate, resolve: finishWrite } = Promise.withResolvers();
  const rs = new ReadableStream({
    start(c) { rc = c; },
    cancel: common.mustCall((r) => { log.push(`source cancel(${r})`); }),
  });
  const ws = new WritableStream({
    write: common.mustCall((chunk) => {
      log.push(`sink write(${chunk})`);
      return writeGate;
    }),
  });

  const pipe = rs.pipeTo(ws, { signal: ac.signal, preventAbort: true })
    .then(common.mustNotCall(), (e) => { log.push(`pipeTo rejected(${e})`); });

  await tick();
  rc.enqueue('early');
  ac.abort('A');
  await tick();
  assert.deepStrictEqual(log, ['sink write(early)']);

  log.push('sink write settled');
  finishWrite();
  await pipe;

  assert.deepStrictEqual(log, [
    'sink write(early)',
    'sink write settled',
    'source cancel(A)',
    'pipeTo rejected(A)',
  ]);
}

async function testByteStreamAbortListenerEnqueuesChunk() {
  const log = [];
  const ac = new AbortController();
  let rc;
  const rs = new ReadableStream({
    type: 'bytes',
    start(c) { rc = c; },
    cancel: common.mustCall((r) => { log.push(`source cancel(${r})`); }),
  });
  const ws = new WritableStream({
    write: common.mustCall((chunk) => {
      log.push(`sink write(${chunk[0]})`);
    }),
  });

  const pipe = rs.pipeTo(ws, { signal: ac.signal, preventAbort: true })
    .then(common.mustNotCall(), (e) => { log.push(`pipeTo rejected(${e})`); });

  ac.signal.addEventListener('abort', common.mustCall(() => {
    rc.enqueue(new Uint8Array([42]));
  }));

  await tick();
  ac.abort('A');
  await pipe;

  assert.deepStrictEqual(log, [
    'sink write(42)',
    'source cancel(A)',
    'pipeTo rejected(A)',
  ]);
}

async function testLateChunkDestErroredDoesNotHang() {
  const destError = new Error('dest errored');
  const ac = new AbortController();
  let rc;
  let wc;
  const rs = new ReadableStream({
    start(c) { rc = c; },
  });
  const ws = new WritableStream({
    start(c) { wc = c; },
    write: common.mustNotCall(),
  });

  const pipe = rs.pipeTo(ws, { signal: ac.signal, preventAbort: true });
  ac.signal.addEventListener('abort', common.mustCall(() => {
    rc.enqueue('late');
    wc.error(destError);
  }));

  await tick();
  ac.abort('A');
  await assert.rejects(pipe, (err) => err === destError);
  assert.strictEqual(rs.locked, false);
  assert.strictEqual(ws.locked, false);
}

async function testPreventBothStillWaitsForLateChunk() {
  const log = [];
  const ac = new AbortController();
  let rc;
  const { promise: writeGate, resolve: finishWrite } = Promise.withResolvers();
  const rs = new ReadableStream({
    start(c) { rc = c; },
    cancel: common.mustNotCall(),
  });
  const ws = new WritableStream({
    write: common.mustCall((chunk) => {
      log.push(`sink write(${chunk})`);
      return writeGate;
    }),
    abort: common.mustNotCall(),
  });

  const pipe = rs.pipeTo(ws, {
    signal: ac.signal,
    preventAbort: true,
    preventCancel: true,
  }).then(common.mustNotCall(), (e) => { log.push(`pipeTo rejected(${e})`); });

  ac.signal.addEventListener('abort', common.mustCall(() => {
    rc.enqueue('late');
  }));

  await tick();
  ac.abort('A');
  await tick();
  assert.strictEqual(rs.locked, true);
  assert.strictEqual(ws.locked, true);
  assert.deepStrictEqual(log, ['sink write(late)']);

  log.push('sink write settled');
  finishWrite();
  await pipe;

  assert.strictEqual(rs.locked, false);
  assert.strictEqual(ws.locked, false);
  assert.deepStrictEqual(log, [
    'sink write(late)',
    'sink write settled',
    'pipeTo rejected(A)',
  ]);
}

async function testAbortWithNoPendingReadStillShutsDown() {
  const log = [];
  const ac = new AbortController();
  const rs = new ReadableStream({
    cancel: common.mustCall((r) => { log.push(`source cancel(${r})`); }),
  });
  const ws = new WritableStream({
    write: common.mustNotCall(),
  }, { highWaterMark: 0 });

  const pipe = rs.pipeTo(ws, { signal: ac.signal, preventAbort: true })
    .then(common.mustNotCall(), (e) => { log.push(`pipeTo rejected(${e})`); });

  await tick();
  ac.abort('A');
  await pipe;

  assert.deepStrictEqual(log, [
    'source cancel(A)',
    'pipeTo rejected(A)',
  ]);
}

(async () => {
  await testAbortListenerEnqueuesChunk();
  await testAbortListenerEnqueuesChunkAsyncWrite();
  await testAbortListenerEnqueuesChunkDefaultOptions();
  await testAbortListenerEnqueuesUndefinedChunk();
  await testEnqueueBeforeAbortAsyncWrite();
  await testByteStreamAbortListenerEnqueuesChunk();
  await testLateChunkDestErroredDoesNotHang();
  await testPreventBothStillWaitsForLateChunk();
  await testAbortWithNoPendingReadStillShutsDown();
})().then(common.mustCall());

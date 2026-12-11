// Flags: --experimental-stream-iter
'use strict';

const common = require('../common');
const assert = require('assert');
const {
  array,
  arraySync,
  broadcast,
  pipeTo,
  pipeToSync,
  push,
  share,
  shareSync,
} = require('stream/iter');

const kResizeError = {
  code: 'ERR_INVALID_STATE',
  message: /resized or detached/,
};

async function testBufferedViewMutationRejected() {
  const resizable = new ArrayBuffer(1, { maxByteLength: 2 });
  const growable = new SharedArrayBuffer(1, { maxByteLength: 2 });
  const detachable = new ArrayBuffer(1);
  const cases = [
    [new Uint8Array(resizable), () => resizable.resize(2)],
    [new Uint8Array(growable), () => growable.grow(2)],
    [new Uint8Array(detachable), () => {
      structuredClone(detachable, { transfer: [detachable] });
    }],
  ];

  for (const [view, mutate] of cases) {
    const { writer, readable } = push();
    assert.strictEqual(writer.writeSync(view), true);
    mutate();
    if (view.buffer === detachable) {
      await assert.rejects(
        readable[Symbol.asyncIterator]().next(),
        kResizeError,
      );
    } else {
      // Shared and resizable memory is copied when it is written: resizing
      // it afterwards does not change what was written.
      const { value } = await readable[Symbol.asyncIterator]().next();
      assert.deepStrictEqual(value, [new Uint8Array(1)]);
    }
  }
}

// Several buffered writes, single chunks and batches, read as one batch:
// they are delivered in order, and a view detached after it was written
// among them rejects the read.
async function testBufferedEntriesReadTogether() {
  {
    const { writer, readable } = push();
    writer.writeSync(Uint8Array.of(1));
    writer.writevSync([Uint8Array.of(2), Uint8Array.of(3)]);
    writer.writeSync(Uint8Array.of(4));
    writer.endSync();
    const batches = await array(readable);
    assert.deepStrictEqual(batches.map((c) => c[0]), [1, 2, 3, 4]);
  }
  for (const single of [true, false]) {
    const buffer = new ArrayBuffer(1);
    const { writer, readable } = push();
    writer.writeSync(Uint8Array.of(1));
    writer.writevSync([Uint8Array.of(2), Uint8Array.of(3)]);
    if (single) {
      writer.writeSync(new Uint8Array(buffer));
    } else {
      writer.writevSync([Uint8Array.of(4), new Uint8Array(buffer)]);
    }
    buffer.transfer();
    await assert.rejects(
      readable[Symbol.asyncIterator]().next(),
      kResizeError,
    );
  }
}

async function testDropOldestUsesAcceptedByteLength() {
  const buffer = new ArrayBuffer(16384);
  const { writer, broadcast: bc } = broadcast({
    budget: 16384,
    backpressure: 'drop-oldest',
  });
  const iterator = bc.push()[Symbol.asyncIterator]();

  assert.strictEqual(writer.writeSync(new Uint8Array(buffer)), true);
  buffer.transfer();
  assert.strictEqual(writer.writeSync(Uint8Array.of(2)), true);
  assert.strictEqual(writer.writeSync(Uint8Array.of(3)), true);
  writer.endSync();

  assert.strictEqual((await iterator.next()).value[0][0], 2);
  assert.strictEqual((await iterator.next()).value[0][0], 3);
  assert.strictEqual((await iterator.next()).done, true);
}

async function testPendingWritesRejectResizedViews() {
  const pushResult = push({ budget: 16384, backpressure: 'unbounded' });
  assert.strictEqual(
    pushResult.writer.writeSync(new Uint8Array(16384)), true);
  const pushBuffer = new ArrayBuffer(1);
  const pushPending = pushResult.writer.write(new Uint8Array(pushBuffer));
  const pushRejected = assert.rejects(pushPending, kResizeError);
  pushBuffer.transfer();
  const pushIterator = pushResult.readable[Symbol.asyncIterator]();
  assert.strictEqual((await pushIterator.next()).done, false);
  await pushRejected;
  pushResult.writer.endSync();
  assert.strictEqual((await pushIterator.next()).done, true);

  const { writer, broadcast: bc } = broadcast({
    budget: 16384,
    backpressure: 'unbounded',
  });
  const broadcastIterator = bc.push()[Symbol.asyncIterator]();
  assert.strictEqual(writer.writeSync(new Uint8Array(16384)), true);
  const broadcastBuffer = new ArrayBuffer(1);
  const broadcastPending = writer.write(new Uint8Array(broadcastBuffer));
  const broadcastRejected = assert.rejects(broadcastPending, kResizeError);
  broadcastBuffer.transfer();
  assert.strictEqual((await broadcastIterator.next()).done, false);
  await broadcastRejected;
  writer.endSync();
  assert.strictEqual((await broadcastIterator.next()).done, true);
}

async function testBroadcastRejectsResizedBufferedView() {
  const buffer = new ArrayBuffer(1);
  const { writer, broadcast: bc } = broadcast();
  const iterator = bc.push()[Symbol.asyncIterator]();

  assert.strictEqual(writer.writeSync(new Uint8Array(buffer)), true);
  buffer.transfer();

  await assert.rejects(iterator.next(), kResizeError);
  await assert.rejects(writer.end(), kResizeError);
}

// The same, for a view buffered in a batch of several chunks.
async function testBufferedBatchViewResizeRejected() {
  {
    const buffer = new ArrayBuffer(1);
    const { writer, broadcast: bc } = broadcast();
    const iterator = bc.push()[Symbol.asyncIterator]();
    assert.strictEqual(
      writer.writevSync([Uint8Array.of(1), new Uint8Array(buffer)]), true);
    buffer.transfer();
    await assert.rejects(iterator.next(), kResizeError);
    await assert.rejects(writer.end(), kResizeError);
  }
  {
    const buffer = new ArrayBuffer(1);
    const shared = share([[Uint8Array.of(1), new Uint8Array(buffer)]]);
    const first = shared.pull()[Symbol.asyncIterator]();
    const second = shared.pull()[Symbol.asyncIterator]();
    assert.strictEqual((await first.next()).value.length, 2);
    buffer.transfer();
    await assert.rejects(second.next(), kResizeError);
  }
}

async function testShareRejectsResizedBufferedView() {
  const asyncBuffer = new ArrayBuffer(1);
  const shared = share([[new Uint8Array(asyncBuffer)]]);
  const first = shared.pull()[Symbol.asyncIterator]();
  const second = shared.pull()[Symbol.asyncIterator]();

  assert.strictEqual((await first.next()).done, false);
  asyncBuffer.transfer();
  await assert.rejects(second.next(), kResizeError);

  const syncBuffer = new ArrayBuffer(1);
  const sharedSync = shareSync([[new Uint8Array(syncBuffer)]]);
  const firstSync = sharedSync.pull()[Symbol.iterator]();
  const secondSync = sharedSync.pull()[Symbol.iterator]();

  assert.strictEqual(firstSync.next().done, false);
  syncBuffer.transfer();
  assert.throws(() => secondSync.next(), kResizeError);
}

async function testConsumersRejectResizedViews() {
  const asyncBuffer = new ArrayBuffer(1);
  async function* asyncSource() {
    yield [new Uint8Array(asyncBuffer)];
    asyncBuffer.transfer();
  }
  await assert.rejects(array(asyncSource(), { limit: 1 }), kResizeError);

  const syncBuffer = new ArrayBuffer(1);
  function* syncSource() {
    yield [new Uint8Array(syncBuffer)];
    syncBuffer.transfer();
  }
  assert.throws(() => arraySync(syncSource(), { limit: 1 }), kResizeError);
}

async function testPipeRejectsWriterResize() {
  const asyncBuffer = new ArrayBuffer(1);
  const asyncWriter = {
    write() {
      asyncBuffer.transfer();
    },
    fail: common.mustCall(),
  };
  await assert.rejects(
    pipeTo([new Uint8Array(asyncBuffer)], asyncWriter),
    kResizeError,
  );

  const syncBuffer = new ArrayBuffer(1);
  const syncWriter = {
    writeSync() {
      syncBuffer.transfer();
      return true;
    },
    fail: common.mustCall(),
  };
  assert.throws(
    () => pipeToSync(
      [new Uint8Array(syncBuffer)], syncWriter, { preventClose: true }),
    kResizeError,
  );
}

// Single-chunk batches are checked around writeSync() without a snapshot
// object. Detaching the view in writeSync() must still be rejected. Views on
// resizable ArrayBuffers and growable SharedArrayBuffers are copied when
// they are received, so resizing them in writeSync() changes nothing.
async function testPipeRejectsSyncWriteDetachOrResize() {
  const cases = [
    ['detach', () => new ArrayBuffer(2), (buffer) => buffer.transfer()],
    ['resize', () => new ArrayBuffer(1, { maxByteLength: 2 }),
     (buffer) => buffer.resize(2)],
    ['grow shared', () => new SharedArrayBuffer(1, { maxByteLength: 2 }),
     (buffer) => buffer.grow(2)],
  ];
  for (const [name, createBuffer, change] of cases) {
    const asyncBuffer = createBuffer();
    const asyncPipe = pipeTo([new Uint8Array(asyncBuffer)], {
      writeSync() {
        change(asyncBuffer);
        return true;
      },
      write: common.mustNotCall(),
      fail: common.mustCall(name === 'detach' ? 1 : 0),
    }, { preventClose: true });
    if (name === 'detach') {
      await assert.rejects(asyncPipe, kResizeError);
    } else {
      assert.strictEqual(await asyncPipe, 1);
    }

    const syncBuffer = createBuffer();
    const syncWriter = {
      writeSync() {
        change(syncBuffer);
        return true;
      },
      fail: common.mustCall(name === 'detach' ? 1 : 0),
    };
    const syncPipe = () => pipeToSync(
      [new Uint8Array(syncBuffer)], syncWriter, { preventClose: true });
    if (name === 'detach') {
      assert.throws(syncPipe, kResizeError);
    } else {
      assert.strictEqual(syncPipe(), 1);
    }
  }

  // An unchanged view is written; when writeSync() declines it, pipeTo()
  // falls back to write() for it.
  const chunk = Uint8Array.of(1, 2);
  const written = [];
  assert.strictEqual(await pipeTo([chunk], {
    writeSync: () => false,
    write(value) { written.push(value); },
  }, { preventClose: true }), 2);
  assert.deepStrictEqual(written, [chunk]);
}

// Batches of several chunks written one at a time are checked against the
// byteLengths recorded when the batch was accepted, before and after each
// writeSync(). Detaching a later chunk, or the chunk being written, must be
// rejected.
async function testPipeRejectsDetachInMultiChunkBatch() {
  for (const detachIndex of [1, 0]) {
    const asyncBuffers = [new ArrayBuffer(2), new ArrayBuffer(2)];
    const asyncWritten = [];
    await assert.rejects(pipeTo([asyncBuffers.map((b) => new Uint8Array(b))], {
      writeSync(chunk) {
        asyncWritten.push(chunk.byteLength);
        if (asyncWritten.length === 1) asyncBuffers[detachIndex].transfer();
        return true;
      },
      write: common.mustNotCall(),
      fail: common.mustCall(),
    }), kResizeError);
    assert.deepStrictEqual(asyncWritten, [2]);

    const syncBuffers = [new ArrayBuffer(2), new ArrayBuffer(2)];
    const syncWritten = [];
    assert.throws(() => pipeToSync([syncBuffers.map((b) => new Uint8Array(b))], {
      writeSync(chunk) {
        syncWritten.push(chunk.byteLength);
        if (syncWritten.length === 1) syncBuffers[detachIndex].transfer();
        return true;
      },
      fail: common.mustCall(),
    }, { preventClose: true }), kResizeError);
    assert.deepStrictEqual(syncWritten, [2]);
  }

  // When writeSync() declines a chunk, pipeTo() writes the rest of the batch
  // with write().
  const chunks = [Uint8Array.of(1), Uint8Array.of(2, 3), Uint8Array.of(4)];
  const written = [];
  assert.strictEqual(await pipeTo([chunks], {
    writeSync(chunk) {
      if (chunk === chunks[1]) return false;
      written.push(chunk);
      return true;
    },
    write(chunk) { written.push(chunk); },
  }, { preventClose: true }), 4);
  assert.deepStrictEqual(written, chunks);
}

async function testConsumersRejectDetachedViews() {
  // Views of fixed-length buffers are tracked without a full snapshot; they
  // must still be rejected when detached after being accepted.
  const asyncBuffer = new ArrayBuffer(2);
  async function* asyncSource() {
    yield [new Uint8Array(asyncBuffer), Uint8Array.of(1)];
    asyncBuffer.transfer();
  }
  await assert.rejects(array(asyncSource()), kResizeError);
  const limitedBuffer = new ArrayBuffer(2);
  async function* limitedSource() {
    yield [new Uint8Array(limitedBuffer)];
    limitedBuffer.transfer();
  }
  await assert.rejects(array(limitedSource(), { limit: 10 }), kResizeError);

  const syncBuffer = new ArrayBuffer(2);
  function* syncSource() {
    yield [new Uint8Array(syncBuffer, 1)];
    syncBuffer.transfer();
  }
  assert.throws(() => arraySync(syncSource()), kResizeError);

  // Unchanged views are returned as-is.
  const chunk = new Uint8Array(4);
  const [result] = arraySync([[chunk]]);
  assert.strictEqual(result, chunk);
}

// A writer with only write() is checked the same way, before and after each
// write(), and after the promise it returns, if any.
async function testPipeRejectsDetachWithWriteOnly() {
  for (const detachIndex of [1, 0]) {
    const buffers = [new ArrayBuffer(2), new ArrayBuffer(2)];
    const written = [];
    await assert.rejects(pipeTo([buffers.map((b) => new Uint8Array(b))], {
      write(chunk) {
        written.push(chunk.byteLength);
        if (written.length === 1) buffers[detachIndex].transfer();
      },
      fail: common.mustCall(),
    }), kResizeError);
    assert.deepStrictEqual(written, [2]);
  }

  const buffer = new ArrayBuffer(2);
  await assert.rejects(pipeTo([new Uint8Array(buffer)], {
    async write() {
      await null;
      buffer.transfer();
    },
    fail: common.mustCall(),
  }), kResizeError);
}

// A fixed-length view of a resizable buffer is copied when it is written:
// resizing the buffer afterwards, even so that the view is out of bounds,
// does not change what was written.
async function testFixedLengthViewOfResizedBuffer() {
  const buffer = new ArrayBuffer(4, { maxByteLength: 8 });
  const view = new Uint8Array(buffer, 0, 2);
  view.set([1, 2]);
  const { writer, readable } = push();
  assert.strictEqual(writer.writeSync(view), true);
  buffer.resize(8);
  view[0] = 3;
  writer.endSync();
  const [chunk] = await array(readable);
  assert.notStrictEqual(chunk, view);
  assert.deepStrictEqual(chunk, Uint8Array.of(1, 2));

  const { writer: writer2, readable: readable2 } = push();
  assert.strictEqual(writer2.writeSync(view), true);
  buffer.resize(1);
  writer2.endSync();
  assert.deepStrictEqual(await array(readable2), [Uint8Array.of(3, 2)]);
}

Promise.all([
  testPipeRejectsDetachWithWriteOnly(),
  testFixedLengthViewOfResizedBuffer(),
  testBufferedViewMutationRejected(),
  testBufferedEntriesReadTogether(),
  testDropOldestUsesAcceptedByteLength(),
  testPendingWritesRejectResizedViews(),
  testBroadcastRejectsResizedBufferedView(),
  testShareRejectsResizedBufferedView(),
  testBufferedBatchViewResizeRejected(),
  testConsumersRejectResizedViews(),
  testConsumersRejectDetachedViews(),
  testPipeRejectsWriterResize(),
  testPipeRejectsSyncWriteDetachOrResize(),
  testPipeRejectsDetachInMultiChunkBatch(),
]).then(common.mustCall());

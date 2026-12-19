// Flags: --experimental-stream-iter
'use strict';

const common = require('../common');
const assert = require('assert');
const { from, pipeTo } = require('node:stream/iter');
const { setImmediate } = require('node:timers/promises');

// A blocked writer must stop the source even when its next batch is ready.
// The same pipe can switch between byte batches and values needing conversion.
async function testBackpressure() {
  const events = [];
  const gate = Promise.withResolvers();
  const blocked = Promise.withResolvers();
  async function* source() {
    yield [Buffer.from('a')];
    events.push('next');
    yield [];
    yield ['b', Promise.resolve('c')];
    yield Uint8Array.of(100);
    yield [Buffer.from('e')];
  }

  const done = pipeTo(source(), {
    writeSync(chunk) {
      events.push(String.fromCharCode(chunk[0]));
      return chunk[0] !== 97;
    },
    write: common.mustCall((chunk) => {
      assert.strictEqual(chunk[0], 97);
      blocked.resolve();
      return gate.promise;
    }),
    end: common.mustCall(() => events.push('end')),
  });
  await blocked.promise;
  assert.deepStrictEqual(events, ['a']);
  gate.resolve();
  assert.strictEqual(await done, 5);
  assert.deepStrictEqual(events, ['a', 'next', 'b', 'c', 'd', 'e', 'end']);
}

// A previously normalized iterator can already have a read in progress.
// The pipe must queue behind it and receive only the remaining data.
async function testSharedIterator() {
  const gate = Promise.withResolvers();
  let reads = 0;
  const shared = from({
    [Symbol.asyncIterator]() { return this; },
    next() {
      reads++;
      if (reads === 1) return gate.promise;
      if (reads === 2) return { done: false, value: [Uint8Array.of(2)] };
      return { done: true };
    },
  });
  const first = shared.next();
  const done = pipeTo(shared, {
    write: common.mustCall((chunk) => assert.deepStrictEqual(chunk, Uint8Array.of(2))),
  });
  assert.strictEqual(reads, 1);
  gate.resolve({ done: false, value: [Uint8Array.of(1)] });
  assert.deepStrictEqual((await first).value, [Uint8Array.of(1)]);
  assert.strictEqual(await done, 1);
  assert.strictEqual(reads, 3);
}

// If the write fails while flattening an async value, close both iterators
// before failing the writer. Neither cleanup error should mask the write.
async function testNestedFailure() {
  const events = [];
  const error = new Error('write');
  function source(name, value) {
    return {
      [Symbol.asyncIterator]() { return this; },
      next: common.mustCall(async () => ({ value, done: false })),
      return: common.mustCall(async () => {
        events.push(name);
        throw new Error(name);
      }),
    };
  }

  await assert.rejects(pipeTo(source('source', source('nested', 'x')), {
    async write() { throw error; },
    end: common.mustNotCall(),
    fail: common.mustCall((reason) => {
      assert.strictEqual(reason, error);
      events.push('fail');
    }),
  }), (reason) => reason === error);
  assert.deepStrictEqual(events, ['nested', 'source', 'fail']);
}

// Once a synchronous write blocks in the middle of a batch, use write()
// for that chunk and try writeSync() again for the next one.
async function testBatchFallback() {
  async function* source() {
    yield [Uint8Array.of(1), Uint8Array.of(2), Uint8Array.of(3)];
  }

  const calls = [];
  const total = await pipeTo(source(), {
    writeSync(chunk) {
      calls.push(['sync', chunk[0]]);
      return chunk[0] !== 2;
    },
    async write(chunk) { calls.push(['async', chunk[0]]); },
  });
  assert.strictEqual(total, 3);
  assert.deepStrictEqual(calls, [
    ['sync', 1], ['sync', 2], ['async', 2], ['sync', 3],
  ]);
}

// Neither a synchronous fallback nor a late completion may resume the rest
// of an aborted batch.
async function testAbortBatch(pending) {
  const ac = new AbortController();
  const blocked = Promise.withResolvers();
  const gate = Promise.withResolvers();
  const written = [];
  async function* source() {
    yield [Uint8Array.of(1), Uint8Array.of(2)];
  }

  const done = pipeTo(source(), {
    writeSync(chunk) {
      written.push(chunk[0]);
      return false;
    },
    write: common.mustCall(() => {
      blocked.resolve();
      if (pending) return gate.promise;
      ac.abort();
    }),
    end: common.mustNotCall(),
    fail: common.mustCall(),
  }, { signal: ac.signal });

  await blocked.promise;
  if (pending) ac.abort();
  await assert.rejects(done, { name: 'AbortError' });
  gate.resolve();
  await setImmediate();
  assert.deepStrictEqual(written, [1]);
}

// If write() transfers the buffer and rejects, observe the rejection even
// though the original view is detached by the time write() returns.
async function testRejectedWrite() {
  const error = new Error('write');
  for (const length of [1, 2]) {
    async function* source() {
      yield Array.from({ length }, () => Uint8Array.of(1));
    }
    await assert.rejects(pipeTo(source(), {
      writeSync: () => false,
      write(chunk) {
        chunk.buffer.transfer();
        return Promise.reject(error);
      },
      fail: common.mustCall((reason) => assert.strictEqual(reason, error)),
    }), (reason) => reason === error);
  }
}

// A write-only writer can detach the view before returning a pending
// promise. The existing immediate validation must not wait for that promise.
async function testPendingDetach() {
  for (const length of [1, 2]) {
    const chunks = Array.from({ length }, () => Uint8Array.of(1));
    await assert.rejects(pipeTo(chunks, {
      write(chunk) {
        chunk.buffer.transfer();
        return new Promise(() => {});
      },
      fail: common.mustCall(),
    }), { code: 'ERR_INVALID_STATE' });
  }
}

// A singleton batch can expose an accessor. Hand the writer the same
// chunk that was validated, even if a second access would replace it.
async function testSingletonAccessor() {
  const chunk = Buffer.from([1, 2]);
  const batch = [];
  Object.defineProperty(batch, 0, {
    get: common.mustCall(() => chunk),
  });
  async function* source() {
    yield batch;
  }
  assert.strictEqual(await pipeTo(source(), {
    writeSync: common.mustCall((value) => {
      assert.strictEqual(value, chunk);
      return true;
    }),
    write: common.mustNotCall(),
  }), 2);
}

// The direct path accepts fixed byte views only. Shared and resizable
// buffers are copied on receipt, whether bare or in a singleton batch.
async function testByteViews() {
  const fixed = Uint8Array.of(1);
  const shared = new Uint8Array(new SharedArrayBuffer(1));
  const resizable = new Uint8Array(new ArrayBuffer(1, { maxByteLength: 2 }));
  shared[0] = 2;
  resizable[0] = 3;
  async function* source() {
    yield fixed;
    yield [shared];
    yield resizable;
  }
  const written = [];
  const total = await pipeTo(source(), {
    write(chunk) { written.push(chunk); },
  });
  shared[0] = 4;
  resizable.buffer.resize(0);
  assert.strictEqual(total, 3);
  assert.strictEqual(written[0], fixed);
  assert.deepStrictEqual(written.map((chunk) => chunk[0]), [1, 2, 3]);
}

// Looking up the method can detach a chunk after the pipe accepted it.
// Taking a new length at that point would count a successful empty write.
async function testDetachInWriterGetter() {
  const chunk = Uint8Array.of(1);
  let reading = false;
  async function* source() {
    reading = true;
    yield [chunk];
  }

  await assert.rejects(pipeTo(source(), {
    get writeSync() {
      if (reading) chunk.buffer.transfer();
      return () => true;
    },
    write: common.mustNotCall(),
    fail: common.mustCall(),
  }), { code: 'ERR_INVALID_STATE' });
}

// When a pending write settles, validate the accepted view before reading
// again. Closing the iterator must run its finally block.
async function testDetachWhileWriting() {
  for (const fallback of [false, true]) {
    const closed = common.mustCall();
    async function* source() {
      try {
        yield Uint8Array.of(1);
        assert.fail('unexpected read');
      } finally {
        closed();
      }
    }

    await assert.rejects(pipeTo(source(), {
      writeSync: fallback ? () => false : undefined,
      async write(chunk) {
        await setImmediate();
        chunk.buffer.transfer();
      },
      fail: common.mustCall(),
      end: common.mustNotCall(),
    }), { code: 'ERR_INVALID_STATE' });
  }
}

// Scalar inputs can be converted without flattening an async iterable.
async function testScalarChunks() {
  async function* source() {
    yield 'Aé\uD800';
    yield Uint8Array.of(4, 5).buffer;
    yield new DataView(Uint8Array.of(0, 6, 7, 0).buffer, 1, 2);
    yield new Uint8Array(0);
    yield [Promise.resolve('B')];
  }
  const writes = [];
  const total = await pipeTo(source(), {
    async write(chunk) { writes.push([...chunk]); },
  });
  assert.deepStrictEqual(writes, [
    [65, 0xc3, 0xa9, 0xef, 0xbf, 0xbd], [4, 5], [6, 7], [], [66],
  ]);
  assert.strictEqual(total, 11);
}

// Split a large batch, then resume reading the source.
async function testBoundedBatches() {
  async function* source() {
    yield Array.from({ length: 130 }, (_, i) => Uint8Array.of(i));
    yield [Uint8Array.of(130)];
  }
  const batches = [];
  const total = await pipeTo(source(), {
    async writev(chunks) {
      batches.push([chunks.length, chunks[0][0], chunks.at(-1)[0]]);
    },
    write(chunk) { batches.push([chunk[0]]); },
  });
  assert.strictEqual(total, 131);
  assert.deepStrictEqual(batches, [[128, 0, 127], [2, 128, 129], [130]]);
}

Promise.all([
  testBackpressure(),
  testSharedIterator(),
  testNestedFailure(),
  testBatchFallback(),
  testAbortBatch(true),
  testAbortBatch(false),
  testRejectedWrite(),
  testPendingDetach(),
  testSingletonAccessor(),
  testByteViews(),
  testDetachInWriterGetter(),
  testDetachWhileWriting(),
  testScalarChunks(),
  testBoundedBatches(),
]).then(common.mustCall());

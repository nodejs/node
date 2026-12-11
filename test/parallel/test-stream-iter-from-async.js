// Flags: --experimental-stream-iter
'use strict';

const common = require('../common');
const assert = require('assert');
const { bytes, from, text, Stream } = require('stream/iter');
const { setImmediate } = require('timers/promises');

async function testFromString() {
  const readable = from('hello-async');
  const batches = [];
  for await (const batch of readable) {
    batches.push(batch);
  }
  assert.strictEqual(batches.length, 1);
  assert.deepStrictEqual(batches[0][0],
                         new TextEncoder().encode('hello-async'));
}

async function testFromAsyncGenerator() {
  async function* gen() {
    yield new Uint8Array([10, 20]);
    yield new Uint8Array([30, 40]);
  }
  const readable = from(gen());
  const batches = [];
  for await (const batch of readable) {
    batches.push(batch);
  }
  assert.strictEqual(batches.length, 2);
  assert.deepStrictEqual(batches[0][0], new Uint8Array([10, 20]));
  assert.deepStrictEqual(batches[1][0], new Uint8Array([30, 40]));
}

async function testFromAsyncIteratorResultShapes() {
  const wrappers = [
    (result) => result,
    (result) => ({
      then(resolve) {
        resolve(result);
      },
    }),
  ];

  for (const wrap of wrappers) {
    let done = false;
    const source = {
      [Symbol.asyncIterator]() {
        return {
          next() {
            if (done) return wrap({ done: true });
            done = true;
            return wrap({ done: false, value: 'data' });
          },
        };
      },
    };

    assert.strictEqual(await text(from(source)), 'data');
  }
}

async function testFromSourceErrorDoesNotWaitForReturn() {
  const reason = new Error('source failed');
  const source = {
    [Symbol.asyncIterator]() {
      return {
        next() {
          return Promise.reject(reason);
        },
        return() {
          return new Promise(() => {});
        },
      };
    },
  };

  await assert.rejects(
    from(source).next(),
    (error) => error === reason,
  );
}

async function testFromBoundsNestedAsyncIterable() {
  let nestedClosed = false;
  async function* nested() {
    try {
      let value = 0;
      while (true) yield new Uint8Array([value++]);
    } finally {
      nestedClosed = true;
    }
  }

  async function* source() {
    yield nested();
  }

  const iterator = from(source())[Symbol.asyncIterator]();
  const first = await iterator.next();
  assert.strictEqual(first.done, false);
  assert.ok(first.value.length > 0);
  assert.ok(first.value.length <= 128);

  await iterator.return();
  assert.strictEqual(nestedClosed, true);
}

async function testFromDoesNotHoldBackNestedAsyncIterable() {
  // Chunks from a nested async iterable must be delivered as they become
  // available, not held back until the nested iterable produces more data
  // or ends.
  const { promise: release, resolve } = Promise.withResolvers();
  async function* nested() {
    yield new Uint8Array([1]);
    await release;
    yield new Uint8Array([2]);
  }

  async function* source() {
    yield nested();
    yield [new Uint8Array([3]), Promise.resolve(new Uint8Array([4]))];
  }

  const iterator = from(source())[Symbol.asyncIterator]();
  assert.deepStrictEqual({ ...await iterator.next() },
                         { done: false, value: [new Uint8Array([1])] });
  resolve();
  const rest = [];
  for (let r = await iterator.next(); !r.done; r = await iterator.next()) {
    for (const chunk of r.value) rest.push(chunk[0]);
  }
  assert.deepStrictEqual(rest, [2, 3, 4]);
}

async function testFromBoundsPreBatchedAsyncValues() {
  // An async source yielding an already-batched Uint8Array[] larger than the
  // batch bound is split, like the same batch from a sync source.
  const big = Array.from({ length: 300 }, (_, i) => new Uint8Array([i & 0xff]));
  async function* source() {
    yield big;
  }
  const sizes = [];
  for await (const batch of from(source())) sizes.push(batch.length);
  assert.deepStrictEqual(sizes, [128, 128, 44]);

  // Batches within the bound are still passed through as-is.
  const small = [new Uint8Array([1]), new Uint8Array([2])];
  async function* smallSource() {
    yield small;
  }
  for await (const batch of from(smallSource())) {
    assert.strictEqual(batch, small);
  }
}

async function testFromSyncIterableAsAsync() {
  // Sync iterable passed to from() should work
  function* gen() {
    yield new Uint8Array([1]);
    yield new Uint8Array([2]);
  }
  const readable = from(gen());
  const batches = [];
  for await (const batch of readable) {
    batches.push(batch);
  }
  // Sync iterables get batched together into a single batch
  assert.strictEqual(batches.length, 1);
  assert.strictEqual(batches[0].length, 2);
  assert.deepStrictEqual(batches[0][0], new Uint8Array([1]));
  assert.deepStrictEqual(batches[0][1], new Uint8Array([2]));
}

async function testFromSyncIterableAwaitsPromiseValues() {
  const result = await text(from([Promise.resolve('promise-value')]));
  assert.strictEqual(result, 'promise-value');
}

async function testFromSyncIterableRejectsNestedAsyncIterable() {
  async function* asyncGenerator() {
    yield 'data';
  }

  await assert.rejects(
    () => text(from([asyncGenerator()])),
    { code: 'ERR_INVALID_ARG_TYPE' },
  );
}

async function testFromSyncIterableRejectsNestedToAsyncStreamable() {
  const obj = {
    [Symbol.for('Stream.toAsyncStreamable')]() {
      return 'data';
    },
  };

  await assert.rejects(
    () => text(from([obj])),
    { code: 'ERR_INVALID_ARG_TYPE' },
  );
}

async function testFromToAsyncStreamableProtocol() {
  const sym = Symbol.for('Stream.toAsyncStreamable');
  const obj = {
    [sym]() {
      return 'async-protocol-data';
    },
  };
  async function* gen() {
    yield obj;
  }
  const readable = from(gen());
  const batches = [];
  for await (const batch of readable) {
    batches.push(batch);
  }
  assert.strictEqual(batches.length, 1);
  assert.deepStrictEqual(batches[0][0],
                         new TextEncoder().encode('async-protocol-data'));
}

function testFromRejectsNonStreamable() {
  assert.throws(
    () => from(12345),
    { code: 'ERR_INVALID_ARG_TYPE' },
  );
  assert.throws(
    () => from(null),
    { code: 'ERR_INVALID_ARG_TYPE' },
  );
}

async function testFromEmptyArray() {
  const readable = from([]);
  const batches = [];
  for await (const batch of readable) {
    batches.push(batch);
  }
  assert.strictEqual(batches.length, 0);
}

// Also accessible via Stream namespace
async function testStreamNamespace() {
  const readable = Stream.from('via-namespace');
  const batches = [];
  for await (const batch of readable) {
    batches.push(batch);
  }
  assert.strictEqual(batches.length, 1);
  assert.deepStrictEqual(batches[0][0], new TextEncoder().encode('via-namespace'));
}

async function testCustomToStringInStreamRejects() {
  // Objects with custom toString but no toStreamable protocol are rejected.
  // Use toStreamable protocol instead.
  const obj = { toString() { return 'from toString'; } };
  async function* source() {
    yield obj;
  }
  await assert.rejects(
    () => text(from(source())),
    { code: 'ERR_INVALID_ARG_TYPE' },
  );
}

async function testCustomToPrimitiveInStreamRejects() {
  // Objects with Symbol.toPrimitive but no toStreamable protocol are rejected.
  const obj = {
    [Symbol.toPrimitive](hint) {
      if (hint === 'string') return 'from toPrimitive';
      return 42;
    },
  };
  async function* source() {
    yield obj;
  }
  await assert.rejects(
    () => text(from(source())),
    { code: 'ERR_INVALID_ARG_TYPE' },
  );
}

async function testToStreamableProtocolInStream() {
  // Objects should use toStreamable protocol instead of toString
  const obj = {
    [Symbol.for('Stream.toStreamable')]() { return 'from protocol'; },
  };
  async function* source() {
    yield obj;
  }
  const result = await text(from(source()));
  assert.strictEqual(result, 'from protocol');
}

// Both toAsyncStreamable and toStreamable: async takes precedence
async function testFromAsyncStreamablePrecedence() {
  const obj = {
    [Symbol.for('Stream.toStreamable')]() { return 'sync version'; },
    [Symbol.for('Stream.toAsyncStreamable')]() { return 'async version'; },
  };
  async function* gen() { yield obj; }
  const result = await text(from(gen()));
  assert.strictEqual(result, 'async version');
}

// Top-level toAsyncStreamable protocol on input to from()
async function testFromTopLevelToAsyncStreamable() {
  const obj = {
    [Symbol.for('Stream.toAsyncStreamable')]() {
      return 'top-level-async';
    },
  };
  const result = await text(from(obj));
  assert.strictEqual(result, 'top-level-async');
}

// Top-level toAsyncStreamable returning a Promise
async function testFromTopLevelToAsyncStreamablePromise() {
  const obj = {
    [Symbol.for('Stream.toAsyncStreamable')]() {
      return Promise.resolve('async-promise');
    },
  };
  const result = await text(from(obj));
  assert.strictEqual(result, 'async-promise');
}

// Top-level toStreamable protocol on input to from()
async function testFromTopLevelToStreamable() {
  const obj = {
    [Symbol.for('Stream.toStreamable')]() {
      return 'top-level-sync';
    },
  };
  const result = await text(from(obj));
  assert.strictEqual(result, 'top-level-sync');
}

// Top-level: toAsyncStreamable takes precedence over toStreamable
async function testFromTopLevelAsyncPrecedence() {
  const obj = {
    [Symbol.for('Stream.toStreamable')]() { return 'sync'; },
    [Symbol.for('Stream.toAsyncStreamable')]() { return 'async'; },
  };
  const result = await text(from(obj));
  assert.strictEqual(result, 'async');
}

// Top-level: toAsyncStreamable takes precedence over Symbol.asyncIterator
async function testFromTopLevelProtocolOverIterator() {
  const obj = {
    [Symbol.for('Stream.toAsyncStreamable')]() { return 'from-protocol'; },
    async *[Symbol.asyncIterator]() { yield [new TextEncoder().encode('from-iterator')]; },
  };
  const result = await text(from(obj));
  assert.strictEqual(result, 'from-protocol');
}

async function testFromHandlesProtocolRejectionUntilIteration() {
  const reason = new Error('protocol failed');
  const iterable = from({
    [Symbol.for('Stream.toAsyncStreamable')]: common.mustCall(
      () => Promise.reject(reason)),
  });

  await setImmediate();
  await assert.rejects(
    iterable[Symbol.asyncIterator]().next(),
    (error) => error === reason,
  );
}

async function testFromReturnCancelsPendingPromises() {
  const toAsyncStreamable = Symbol.for('Stream.toAsyncStreamable');
  const createSources = [
    (promise) => from([promise]),
    (promise) => from({
      [Symbol.asyncIterator]() {
        let done = false;
        return {
          next() {
            if (done) return { done: true };
            done = true;
            return { done: false, value: promise };
          },
        };
      },
    }),
    (promise) => from({
      [toAsyncStreamable]() {
        return promise;
      },
    }),
  ];

  for (const createSource of createSources) {
    const deferred = Promise.withResolvers();
    const iterator = createSource(deferred.promise)[Symbol.asyncIterator]();
    const read = iterator.next();
    await setImmediate();

    const closed = iterator.return();
    const [readResult, result] = await Promise.all([read, closed]);
    assert.deepStrictEqual({ ...readResult }, { done: true, value: undefined });
    assert.strictEqual(result.done, true);
    deferred.resolve('late value');
  }
}

function createPendingNestedSource(
  returnResult = () => ({ done: true })) {
  const started = Promise.withResolvers();
  const pending = Promise.withResolvers();
  let returned = false;
  const nested = {
    [Symbol.asyncIterator]() {
      return {
        next() {
          started.resolve();
          return pending.promise;
        },
        return() {
          returned = true;
          return returnResult();
        },
      };
    },
  };

  async function* source() {
    yield nested;
  }

  return {
    source: source(),
    started: started.promise,
    resolve: pending.resolve,
    wasReturned() {
      return returned;
    },
  };
}

async function testFromReturnClosesPendingNestedIterator() {
  const fixture = createPendingNestedSource();
  const iterator = from(fixture.source)[Symbol.asyncIterator]();
  const read = iterator.next();
  await fixture.started;

  const closed = iterator.return();
  const [readResult] = await Promise.all([read, closed]);
  assert.deepStrictEqual({ ...readResult }, { done: true, value: undefined });
  assert.strictEqual(fixture.wasReturned(), true);
  fixture.resolve({ done: true });
}

async function testConsumerAbortClosesPendingNestedIterator() {
  const fixture = createPendingNestedSource();
  const controller = new AbortController();
  const reason = new Error('consumer cancelled');
  const consumed = bytes(fixture.source, { signal: controller.signal });
  await fixture.started;

  const rejected = assert.rejects(consumed, (error) => error === reason);
  controller.abort(reason);
  await rejected;
  await setImmediate();
  assert.strictEqual(fixture.wasReturned(), true);
  fixture.resolve({ done: true });
}

async function testFromCancellationHandlesCleanupRejection() {
  const fixture = createPendingNestedSource(
    () => Promise.reject(new Error('cleanup failed')));
  const iterator = from(fixture.source)[Symbol.asyncIterator]();
  const read = iterator.next();
  await fixture.started;

  const [readResult] = await Promise.all([read, iterator.return()]);
  assert.deepStrictEqual({ ...readResult }, { done: true, value: undefined });
  await setImmediate();
  assert.strictEqual(fixture.wasReturned(), true);
  fixture.resolve({ done: true });
}

// DataView input should be converted to Uint8Array (zero-copy)
async function testFromDataView() {
  const buf = new ArrayBuffer(5);
  const view = new DataView(buf);
  // Write "hello" into the DataView
  view.setUint8(0, 0x68); // h
  view.setUint8(1, 0x65); // e
  view.setUint8(2, 0x6c); // l
  view.setUint8(3, 0x6c); // l
  view.setUint8(4, 0x6f); // o
  const result = await text(from(view));
  assert.strictEqual(result, 'hello');
}

function testFromNullThrows() {
  assert.throws(() => from(null), { code: 'ERR_INVALID_ARG_TYPE' });
}

function testFromUndefinedThrows() {
  assert.throws(() => from(undefined), { code: 'ERR_INVALID_ARG_TYPE' });
}

async function testFromFunctionWithProtocols() {
  // Functions are objects and may implement the protocols.
  function asyncSource() {}
  asyncSource[Symbol.for('Stream.toAsyncStreamable')] =
    async () => 'async-function';
  assert.strictEqual(await text(from(asyncSource)), 'async-function');

  function syncSource() {}
  syncSource[Symbol.for('Stream.toStreamable')] = () => 'sync-function';
  assert.strictEqual(await text(from(syncSource)), 'sync-function');

  async function* nested() {
    yield asyncSource;
    yield syncSource;
  }
  assert.strictEqual(await text(from(nested())),
                     'async-functionsync-function');

  // A function without a protocol is still rejected.
  assert.throws(() => from(() => {}), { code: 'ERR_INVALID_ARG_TYPE' });
}

// from() reads async sources like an async generator looping over them with
// for await. The tests below check the parts of that behavior that are
// observable from the source: when it is read and closed.

// Creates an async iterable source of `values`, recording calls in `log`.
function createLoggedSource(log, values, { failAt = -1, returnError } = {}) {
  let i = 0;
  return {
    [Symbol.asyncIterator]() {
      log.push('iterator');
      return {
        async next() {
          log.push(`next ${i}`);
          if (i === failAt) {
            i++;
            throw new Error('source failed');
          }
          if (i >= values.length) return { done: true, value: undefined };
          return { done: false, value: values[i++] };
        },
        async return() {
          log.push('return');
          if (returnError !== undefined) throw returnError;
          return { done: true, value: undefined };
        },
      };
    },
  };
}

async function settle(log, label, promise) {
  try {
    const result = await promise;
    log.push(`${label}: ${result.done ? 'done' : result.value.length}`);
  } catch (error) {
    const reason = error.name === 'AbortError' ? error.name :
      error.code ?? error.message;
    log.push(`${label}: ${reason}`);
  }
}

async function testFromQueuesConcurrentNext() {
  const log = [];
  const iterator = from(createLoggedSource(log, [
    Uint8Array.of(1), Uint8Array.of(2),
  ]))[Symbol.asyncIterator]();
  const results = [iterator.next(), iterator.next(), iterator.next()];
  for (let i = 0; i < results.length; i++) {
    await settle(log, `result ${i}`, results[i]);
  }
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'next 1', 'result 0: 1', 'next 2', 'result 1: 1',
    'result 2: done',
  ]);
}

async function testFromSplitsOversizedBatches() {
  const log = [];
  const batch = Array.from({ length: 300 }, () => new Uint8Array(1));
  const iterator = from(createLoggedSource(log, [batch, [], [batch[0]]]))[
    Symbol.asyncIterator]();
  for (let i = 0; i < 5; i++) await settle(log, `result ${i}`, iterator.next());
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'result 0: 128', 'result 1: 128', 'result 2: 44',
    'next 1', 'next 2', 'result 3: 1', 'next 3', 'result 4: done',
  ]);
}

async function testFromSourceErrorDoesNotCloseSource() {
  const log = [];
  const iterator = from(createLoggedSource(log, [Uint8Array.of(1)], {
    failAt: 1,
  }))[Symbol.asyncIterator]();
  for (let i = 0; i < 3; i++) await settle(log, `result ${i}`, iterator.next());
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'result 0: 1', 'next 1', 'result 1: source failed',
    'result 2: done',
  ]);
}

async function testFromNormalizationErrorClosesSource() {
  // A value that cannot be normalized.
  let log = [];
  let iterator = from(createLoggedSource(log, [Uint8Array.of(1), 42]))[
    Symbol.asyncIterator]();
  for (let i = 0; i < 3; i++) await settle(log, `result ${i}`, iterator.next());
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'result 0: 1', 'next 1', 'return',
    'result 1: ERR_INVALID_ARG_TYPE', 'result 2: done',
  ]);

  // A nested async iterable that fails.
  async function* nested() {
    yield Uint8Array.of(2);
    throw new Error('nested failed');
  }
  log = [];
  iterator = from(createLoggedSource(log, [nested()]))[Symbol.asyncIterator]();
  for (let i = 0; i < 3; i++) await settle(log, `result ${i}`, iterator.next());
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'result 0: 1', 'return', 'result 1: nested failed',
    'result 2: done',
  ]);
}

async function testFromReturnAndThrowBeforeStart() {
  const log = [];
  let iterator = from(createLoggedSource(log, [Uint8Array.of(1)]))[
    Symbol.asyncIterator]();
  assert.deepStrictEqual({ ...await iterator.return('v') },
                         { done: true, value: 'v' });
  await settle(log, 'after return', iterator.next());
  iterator = from(createLoggedSource(log, [Uint8Array.of(1)]))[
    Symbol.asyncIterator]();
  await settle(log, 'throw', iterator.throw(new Error('thrown')));
  await settle(log, 'after throw', iterator.next());
  // The source is never read.
  assert.deepStrictEqual(log, [
    'after return: done', 'throw: thrown', 'after throw: done',
  ]);
}

async function testFromReturnAndThrowCloseSource() {
  const returnError = new Error('return failed');
  for (const method of ['return', 'throw']) {
    const log = [];
    let nestedClosed = false;
    async function* nested() {
      try {
        yield Uint8Array.of(1);
        yield Uint8Array.of(2);
      } finally {
        nestedClosed = true;
      }
    }
    const iterator = from(createLoggedSource(log, [nested()], {
      returnError,
    }))[Symbol.asyncIterator]();
    await settle(log, 'result', iterator.next());
    await settle(log, method, iterator[method](new Error('thrown')));
    await settle(log, 'after', iterator.next());
    assert.strictEqual(nestedClosed, true);
    // return() propagates errors from closing the source; throw() keeps its
    // own error.
    assert.deepStrictEqual(log, [
      'iterator', 'next 0', 'result: 1', 'return',
      method === 'return' ? 'return: return failed' : 'throw: thrown',
      'after: done',
    ]);
  }
}

// Creates a sync iterable source of `values`, recording calls in `log`.
function createLoggedSyncSource(log, values, { failAt = -1, returnError } = {}) {
  let i = 0;
  return {
    [Symbol.iterator]() {
      log.push('iterator');
      return {
        next() {
          log.push(`next ${i}`);
          if (i === failAt) {
            i++;
            throw new Error('source failed');
          }
          if (i >= values.length) return { done: true, value: undefined };
          return { done: false, value: values[i++] };
        },
        return() {
          log.push('return');
          if (returnError !== undefined) throw returnError;
          return { done: true, value: undefined };
        },
      };
    },
  };
}

async function testFromSyncSourceBatching() {
  // Single chunks are collected into batches of up to 128 chunks; any other
  // value is yielded after the chunks collected before it.
  const log = [];
  const chunks = Array.from({ length: 130 }, () => new Uint8Array(1));
  const iterator = from(createLoggedSyncSource(log, [
    ...chunks, [Uint8Array.of(1), Uint8Array.of(2)], Uint8Array.of(3), 'ab',
  ]))[Symbol.asyncIterator]();
  for (let i = 0; i < 6; i++) await settle(log, `result ${i}`, iterator.next());
  assert.deepStrictEqual(log, [
    'iterator', ...Array.from({ length: 128 }, (_, i) => `next ${i}`),
    'result 0: 128', 'next 128', 'next 129', 'next 130', 'result 1: 2',
    'result 2: 2', 'next 131', 'next 132', 'result 3: 1', 'result 4: 1',
    'next 133', 'result 5: done',
  ]);
}

async function testFromSyncSourceLargeAndEmptyBatches() {
  // Batches of more than 128 chunks are split, after the chunks collected
  // before them; empty batches only flush collected chunks. Returning while
  // a batch is split closes the source, returning after its last batch
  // does not.
  const large = Array.from({ length: 300 }, () => new Uint8Array(1));
  let log = [];
  let iterator = from(createLoggedSyncSource(log, [
    Uint8Array.of(1), [], [], large, Uint8Array.of(2),
  ]))[Symbol.asyncIterator]();
  for (let i = 0; i < 6; i++) await settle(log, `result ${i}`, iterator.next());
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'next 1', 'result 0: 1', 'next 2', 'next 3',
    'result 1: 128', 'result 2: 128', 'result 3: 44', 'next 4', 'next 5',
    'result 4: 1', 'result 5: done',
  ]);

  log = [];
  iterator = from(createLoggedSyncSource(log, [large]))[
    Symbol.asyncIterator]();
  await settle(log, 'result', iterator.next());
  await settle(log, 'return', iterator.return());
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'result: 128', 'return', 'return: done',
  ]);

  // A result whose value getter throws ends the iteration without closing
  // the source.
  log = [];
  const source = {
    [Symbol.iterator]() {
      return {
        next() {
          log.push('next');
          return { done: false, get value() { throw new Error('getter'); } };
        },
        return() {
          log.push('return');
          return { done: true };
        },
      };
    },
  };
  iterator = from(source)[Symbol.asyncIterator]();
  await settle(log, 'result 0', iterator.next());
  await settle(log, 'result 1', iterator.next());
  assert.deepStrictEqual(log, ['next', 'result 0: getter', 'result 1: done']);

  // The next() method of the source's iterator is read once, as for...of
  // reads it.
  let reads = 0;
  let count = 0;
  const accessorSource = {
    [Symbol.iterator]() {
      return {
        get next() {
          reads++;
          return () => (count < 3 ?
            { done: false, value: [Uint8Array.of(count++)] } :
            { done: true, value: undefined });
        },
      };
    },
  };
  const chunks = [];
  for await (const batch of from(accessorSource)) chunks.push(...batch);
  assert.deepStrictEqual(chunks, [
    Uint8Array.of(0), Uint8Array.of(1), Uint8Array.of(2),
  ]);
  assert.strictEqual(reads, 1);
}

async function testFromSyncSourceErrors() {
  // An error from the source does not close it.
  let log = [];
  let iterator = from(createLoggedSyncSource(log, [[Uint8Array.of(1)]], {
    failAt: 1,
  }))[Symbol.asyncIterator]();
  for (let i = 0; i < 3; i++) await settle(log, `result ${i}`, iterator.next());
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'result 0: 1', 'next 1', 'result 1: source failed',
    'result 2: done',
  ]);

  // An error processing a value closes it, also after flushing the chunks
  // collected before the value, and when normalizing a promise fails.
  for (const value of [42, Promise.reject(new Error('rejected'))]) {
    log = [];
    iterator = from(createLoggedSyncSource(log, [Uint8Array.of(1), value]))[
      Symbol.asyncIterator]();
    for (let i = 0; i < 3; i++) {
      await settle(log, `result ${i}`, iterator.next());
    }
    assert.deepStrictEqual(log, [
      'iterator', 'next 0', 'next 1', 'result 0: 1', 'return',
      `result 1: ${value === 42 ? 'ERR_INVALID_ARG_TYPE' : 'rejected'}`,
      'result 2: done',
    ]);
  }
}

async function testFromSyncSourceReturnAndThrow() {
  const returnError = new Error('return failed');
  for (const method of ['return', 'throw']) {
    // While reading the source, it is closed: return() propagates errors
    // from closing it, throw() keeps its own error.
    let log = [];
    let iterator = from(createLoggedSyncSource(log, [
      [Uint8Array.of(1)], [Uint8Array.of(2)],
    ], { returnError }))[Symbol.asyncIterator]();
    await settle(log, 'result', iterator.next());
    await settle(log, method, iterator[method](new Error('thrown')));
    await settle(log, 'after', iterator.next());
    assert.deepStrictEqual(log, [
      'iterator', 'next 0', 'result: 1', 'return',
      method === 'return' ? 'return: return failed' : 'throw: thrown',
      'after: done',
    ]);

    // Once the source has ended, it is not closed.
    log = [];
    iterator = from(createLoggedSyncSource(log, [Uint8Array.of(1)]))[
      Symbol.asyncIterator]();
    await settle(log, 'result', iterator.next());
    await settle(log, method, iterator[method](new Error('thrown')));
    assert.deepStrictEqual(log, [
      'iterator', 'next 0', 'next 1', 'result: 1',
      method === 'return' ? 'return: done' : 'throw: thrown',
    ]);
  }
}

async function testFromSyncSourceCallOrder() {
  // A next() made synchronously after another that finished synchronously
  // runs at once, before a return() made after it. It is still pending,
  // normalizing 'a' asynchronously, when return() is called, and so return()
  // settles it with the end at once and closes the source.
  let log = [];
  let iterator = from(createLoggedSyncSource(log, [
    [Uint8Array.of(1)], 'a', [Uint8Array.of(2)],
  ]))[Symbol.asyncIterator]();
  let results = [iterator.next(), iterator.next(), iterator.return()];
  for (let i = 0; i < results.length; i++) {
    await settle(log, `result ${i}`, results[i]);
  }
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'next 1', 'return', 'result 0: 1', 'result 1: done',
    'result 2: done',
  ]);

  // A next() made while a value is normalized asynchronously is queued
  // behind it, and a return() made then does not wait: the pending calls
  // report the end at once.
  log = [];
  iterator = from(createLoggedSyncSource(log, [
    [Uint8Array.of(1)], Promise.resolve(Uint8Array.of(2)), [Uint8Array.of(3)],
  ]))[Symbol.asyncIterator]();
  results = [iterator.next(), iterator.next(), iterator.next(),
             iterator.return()];
  for (let i = 0; i < results.length; i++) {
    await settle(log, `result ${i}`, results[i]);
  }
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'next 1', 'return', 'result 0: 1',
    'result 1: done', 'result 2: done', 'result 3: done',
  ]);

  // A next() made synchronously after another reads the source at once.
  log = [];
  iterator = from(createLoggedSyncSource(log, [
    [Uint8Array.of(1)], [Uint8Array.of(2)],
  ]))[Symbol.asyncIterator]();
  const first = iterator.next();
  log.push('first called');
  const second = iterator.next();
  log.push('second called');
  await settle(log, 'first', first);
  await settle(log, 'second', second);
  assert.deepStrictEqual(log, [
    'iterator', 'next 0', 'first called', 'next 1', 'second called',
    'first: 1', 'second: 1',
  ]);
}

// from() returns its own results unchanged: they already yield normalized
// batches, and normalizing them again would add a layer to every read.
async function testFromReturnsItsOwnResults() {
  async function* asyncSource() {
    yield 'a';
    yield [new Uint8Array([98])];
  }

  function* syncSource() {
    yield 'c';
    yield new Uint8Array([100]);
  }
  const inputs = [
    [asyncSource(), 'ab'],
    [syncSource(), 'cd'],
    ['ef', 'ef'],
    [[new Uint8Array([103]), new Uint8Array([104])], 'gh'],
    [[], ''],
    [{ [Symbol.for('Stream.toAsyncStreamable')]() { return 'ij'; } }, 'ij'],
  ];
  for (const [input, expected] of inputs) {
    const normalized = from(input);
    assert.strictEqual(from(normalized), normalized);
    assert.strictEqual(await text(from(from(normalized))), expected);
  }
}

// from() of a value needing no normalization reads like an async generator
// yielding its batches: each iteration starts over, return() and throw()
// end it, and arrays are yielded in bounded batches.
async function testFromValueIteration() {
  const chunk = new Uint8Array([1]);
  const source = from(chunk);
  for (let i = 0; i < 2; i++) {
    const batches = await Array.fromAsync(source);
    assert.deepStrictEqual(batches, [[chunk]]);
  }

  let iterator = source[Symbol.asyncIterator]();
  assert.deepStrictEqual({ ...await iterator.return(5) },
                         { done: true, value: 5 });
  assert.strictEqual((await iterator.next()).done, true);

  iterator = source[Symbol.asyncIterator]();
  assert.deepStrictEqual((await iterator.next()).value, [chunk]);
  const error = new Error('thrown');
  await assert.rejects(iterator.throw(error), error);
  assert.strictEqual((await iterator.next()).done, true);

  const chunks = Array.from({ length: 300 }, () => chunk);
  const lengths = (await Array.fromAsync(from(chunks)))
    .map((batch) => batch.length);
  assert.deepStrictEqual(lengths, [128, 128, 44]);
  assert.deepStrictEqual(await Array.fromAsync(from([])), []);
}

Promise.all([
  testFromValueIteration(),
  testFromReturnsItsOwnResults(),
  testFromString(),
  testFromAsyncGenerator(),
  testFromAsyncIteratorResultShapes(),
  testFromSourceErrorDoesNotWaitForReturn(),
  testFromBoundsNestedAsyncIterable(),
  testFromFunctionWithProtocols(),
  testFromDoesNotHoldBackNestedAsyncIterable(),
  testFromBoundsPreBatchedAsyncValues(),
  testFromSyncIterableAsAsync(),
  testFromSyncIterableAwaitsPromiseValues(),
  testFromSyncIterableRejectsNestedAsyncIterable(),
  testFromSyncIterableRejectsNestedToAsyncStreamable(),
  testFromToAsyncStreamableProtocol(),
  testFromRejectsNonStreamable(),
  testFromEmptyArray(),
  testStreamNamespace(),
  testCustomToStringInStreamRejects(),
  testCustomToPrimitiveInStreamRejects(),
  testToStreamableProtocolInStream(),
  testFromAsyncStreamablePrecedence(),
  testFromNullThrows(),
  testFromUndefinedThrows(),
  testFromTopLevelToAsyncStreamable(),
  testFromTopLevelToAsyncStreamablePromise(),
  testFromTopLevelToStreamable(),
  testFromTopLevelAsyncPrecedence(),
  testFromTopLevelProtocolOverIterator(),
  testFromHandlesProtocolRejectionUntilIteration(),
  testFromReturnCancelsPendingPromises(),
  testFromReturnClosesPendingNestedIterator(),
  testConsumerAbortClosesPendingNestedIterator(),
  testFromCancellationHandlesCleanupRejection(),
  testFromDataView(),
  testFromQueuesConcurrentNext(),
  testFromSplitsOversizedBatches(),
  testFromSourceErrorDoesNotCloseSource(),
  testFromNormalizationErrorClosesSource(),
  testFromReturnAndThrowBeforeStart(),
  testFromReturnAndThrowCloseSource(),
  testFromSyncSourceBatching(),
  testFromSyncSourceLargeAndEmptyBatches(),
  testFromSyncSourceErrors(),
  testFromSyncSourceReturnAndThrow(),
  testFromSyncSourceCallOrder(),
]).then(common.mustCall());

// Flags: --experimental-stream-iter
'use strict';

// return() on the iterator of a pull() pipeline or of from() while next()
// calls are pending: the pending calls fulfill with
// { done: true, value: undefined } at once, return() fulfills at once, the
// upstream iterators are closed without waiting for their return(), results
// that come later are ignored, and later next() calls report the end.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { from, fromSync, pull, pullSync } = require('stream/iter');

const done = { done: true, value: undefined };
const toAsyncStreamable = Symbol.for('Stream.toAsyncStreamable');

// An async source whose next() calls stay pending until release(), and
// whose return() never settles (or rejects, with `failReturn`).
function pendingSource(log, { failReturn = false } = {}) {
  const releases = [];
  return {
    source: {
      [Symbol.asyncIterator]() {
        log.push('iterator');
        return {
          next() {
            log.push('next');
            return new Promise((resolve) => {
              releases.push(() => {
                resolve({ done: false, value: [new Uint8Array([1])] });
              });
            });
          },
          return() {
            log.push('return');
            if (failReturn) return Promise.reject(new Error('return failed'));
            return new Promise(() => {});
          },
        };
      },
    },
    release() {
      for (const release of releases.splice(0)) release();
    },
  };
}

// Check that `iterable` behaves as above once `pendingCalls` next() calls
// are pending. `check()` checks what upstream saw after return().
async function checkReturnWithPending(name, iterable, release, check,
                                      pendingCalls = 1) {
  const iterator = iterable[Symbol.asyncIterator]();
  const settled = [];
  const pending = [];
  for (let i = 0; i < pendingCalls; i++) {
    pending.push(iterator.next().then((result) => {
      settled.push(i);
      return result;
    }));
  }
  await setImmediate();
  assert.deepStrictEqual(settled, [], name);

  const returned = iterator.return('value');
  // Everything settles at once, without waiting for upstream.
  const results = await Promise.all([...pending, returned]);
  for (let i = 0; i < pendingCalls; i++) {
    assert.deepStrictEqual({ ...results[i] }, done, `${name}: next ${i}`);
  }
  assert.deepStrictEqual({ ...results[pendingCalls] },
                         { done: true, value: 'value' }, name);
  assert.deepStrictEqual(settled, Array.from({ length: pendingCalls },
                                             (_, i) => i), name);
  await setImmediate();
  check();

  // Later results are ignored.
  release();
  await setImmediate();
  assert.deepStrictEqual({ ...await iterator.next() }, done, name);
  assert.deepStrictEqual({ ...await iterator.return() }, done, name);
}

// A stateful transform that records its cleanup.
function statefulTransform(log) {
  return {
    async *transform(source) {
      try {
        for await (const batch of source) yield batch;
      } finally {
        log.push('finally');
      }
    },
  };
}

const pipelines = {
  'pull()': () => [],
  'pull() with a stateless transform': () => [(batch) => batch],
  'pull() with two stateless transforms': () => [(b) => b, (b) => b],
  'pull() with a signal': () => [{ signal: new AbortController().signal }],
  'pull() with a stateless transform and a signal': () => [
    (batch) => batch, { signal: new AbortController().signal }],
  'pull() with a stateful transform': (log) => [statefulTransform(log)],
};

async function testPull() {
  for (const name in pipelines) {
    for (const pendingCalls of [1, 3]) {
      for (const failReturn of [false, true]) {
        const log = [];
        const { source, release } = pendingSource(log, { failReturn });
        const label = `${name}, ${pendingCalls} pending, ` +
                      `failReturn: ${failReturn}`;
        await checkReturnWithPending(
          label, pull(source, ...pipelines[name](log)), release,
          common.mustCall(() => {
            // The source is closed once, while its next() is pending.
            assert.strictEqual(log.filter((e) => e === 'next').length, 1,
                               label);
            assert.strictEqual(log.filter((e) => e === 'return').length, 1,
                               label);
          }), pendingCalls);
      }
    }
  }
}

// The transforms' signal is still aborted by return(), at once, with an
// AbortError.
async function testPullTransformSignal() {
  // A stateless transform, which gets the signal with the first batch.
  let signal;
  let reads = 0;
  const source = {
    [Symbol.asyncIterator]() {
      return {
        next() {
          if (reads++ === 0) {
            return Promise.resolve({ done: false, value: [new Uint8Array(1)] });
          }
          return new Promise(() => {});
        },
      };
    },
  };
  const stateless = (batch, options) => {
    signal = options.signal;
    return batch;
  };
  const stateful = {
    async *transform(source, options) {
      signal = options.signal;
      for await (const batch of source) yield batch;
    },
  };
  for (const transform of [stateless, stateful]) {
    reads = 0;
    signal = undefined;
    const iterator = pull(source, transform)[Symbol.asyncIterator]();
    await iterator.next();
    const pending = iterator.next();
    await setImmediate();
    assert.strictEqual(signal.aborted, false);
    const returned = iterator.return();
    assert.strictEqual(signal.aborted, true);
    assert.strictEqual(signal.reason.name, 'AbortError');
    assert.deepStrictEqual({ ...await pending }, done);
    await returned;
  }
}

// from() sources whose iterator has a next() pending: reading the source,
// or normalizing a value asynchronously.
const fromSources = {
  'async iterable': (log) => {
    const { source, release } = pendingSource(log);
    return { input: source, release };
  },
  'async iterable, failing return()': (log) => {
    const { source, release } = pendingSource(log, { failReturn: true });
    return { input: source, release };
  },
  'async iterable yielding a pending promise': (log) => {
    const deferred = Promise.withResolvers();
    return {
      input: {
        [Symbol.asyncIterator]() {
          let first = true;
          return {
            next() {
              log.push('next');
              if (!first) return new Promise(() => {});
              first = false;
              return Promise.resolve({ done: false, value: deferred.promise });
            },
            return() {
              log.push('return');
              return new Promise(() => {});
            },
          };
        },
      },
      release: () => deferred.resolve('late'),
    };
  },
  'async iterable yielding a pending async iterable': (log) => {
    const nested = pendingSource(log);
    return {
      input: (async function*() {
        try {
          yield nested.source;
        } finally {
          log.push('outer finally');
        }
      })(),
      release: nested.release,
    };
  },
  'sync iterable yielding a pending promise': (log) => {
    const deferred = Promise.withResolvers();
    return {
      input: {
        [Symbol.iterator]() {
          return {
            next() {
              log.push('next');
              return { done: false, value: deferred.promise };
            },
            return() {
              log.push('return');
              return { done: true };
            },
          };
        },
      },
      release: () => deferred.resolve('late'),
    };
  },
  'toAsyncStreamable with a pending promise': (log) => {
    const deferred = Promise.withResolvers();
    return {
      input: {
        [toAsyncStreamable]() {
          log.push('next');
          return deferred.promise;
        },
      },
      release: () => deferred.resolve('late'),
    };
  },
  'toAsyncStreamable with a pending async iterable': (log) => {
    const { source, release } = pendingSource(log);
    return {
      input: { [toAsyncStreamable]() { return source; } },
      release,
    };
  },
};

async function testFrom() {
  for (const name in fromSources) {
    for (const pendingCalls of [1, 3]) {
      const log = [];
      const { input, release } = fromSources[name](log);
      const label = `from(): ${name}, ${pendingCalls} pending`;
      const check = common.mustCall(() => {
        if (log.includes('iterator')) {
          // The source was read once, and closed once.
          assert.strictEqual(log.filter((e) => e === 'next').length, 1,
                             label);
          assert.strictEqual(log.filter((e) => e === 'return').length, 1,
                             label);
        }
      });
      await checkReturnWithPending(label, from(input), release, check,
                                   pendingCalls);
    }
  }
}

// pull() of a from() source, with no transform: the pipeline is the from()
// iterator.
async function testPullOfFrom() {
  for (const name in fromSources) {
    const log = [];
    const { input, release } = fromSources[name](log);
    await checkReturnWithPending(`pull(from()): ${name}`,
                                 pull(from(input), (batch) => batch),
                                 release, () => {});
  }
}

// return() while no next() is pending still waits for upstream's return(),
// and propagates its errors, as before.
async function testReturnWithoutPending() {
  const error = new Error('return failed');
  const makeSource = () => ({
    [Symbol.asyncIterator]() {
      return {
        next() {
          return Promise.resolve({ done: false, value: [new Uint8Array(1)] });
        },
        return() { return Promise.reject(error); },
      };
    },
  });
  for (const iterable of [from(makeSource()),
                          pull(makeSource(), (batch) => batch)]) {
    const iterator = iterable[Symbol.asyncIterator]();
    await iterator.next();
    await assert.rejects(iterator.return(), error);
  }
}

// pullSync() and fromSync() have no pending calls: return() closes the
// source at once, as before.
function testSync() {
  const log = [];
  const source = {
    [Symbol.iterator]() {
      return {
        next() { return { done: false, value: [new Uint8Array(1)] }; },
        return() { log.push('return'); return { done: true }; },
      };
    },
  };
  for (const iterable of [fromSync(source), pullSync(source, (b) => b)]) {
    const iterator = iterable[Symbol.iterator]();
    assert.strictEqual(iterator.next().done, false);
    assert.strictEqual(iterator.return().done, true);
    assert.strictEqual(iterator.next().done, true);
  }
  assert.deepStrictEqual(log, ['return', 'return']);
}

(async () => {
  await testPull();
  await testPullTransformSignal();
  await testFrom();
  await testPullOfFrom();
  await testReturnWithoutPending();
  testSync();
})().then(common.mustCall());

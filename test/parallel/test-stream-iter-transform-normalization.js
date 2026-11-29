// Flags: --experimental-stream-iter
'use strict';

// Transform output is normalized as from() and fromSync() normalize a value:
// toStreamable / toAsyncStreamable protocols, nested promises (async only),
// rejection of async values in sync pipelines, the bound on protocol
// conversions, and the copy of shared and resizable memory, for stateless
// and stateful transforms in async and sync pipelines.

const common = require('../common');
const assert = require('assert');
const {
  from,
  fromSync,
  pipeTo,
  pipeToSync,
  pull,
  pullSync,
  push,
  share,
  text,
  textSync,
} = require('stream/iter');

const toStreamable = Symbol.for('Stream.toStreamable');
const toAsyncStreamable = Symbol.for('Stream.toAsyncStreamable');
const decoder = new TextDecoder();

function decode(chunks) {
  let result = '';
  for (const chunk of chunks) result += decoder.decode(chunk);
  return result;
}

// Each mode runs a pipeline over the one-batch source 'a' with a transform
// that outputs `out()` for the batch (and nothing for the flush signal), and
// resolves to the text of the output, or returns it for sync modes.
const asyncModes = {
  'stateless': (out) =>
    text(pull(from('a'), (chunks) => (chunks === null ? null : out()))),
  'async stateless': (out) =>
    text(pull(from('a'), async (chunks) => (chunks === null ? null : out()))),
  'stateful': (out) => text(pull(from('a'), {
    async *transform(source) {
      for await (const chunks of source) {
        if (chunks !== null) yield out();
      }
    },
  })),
  // A sync generator: its values are not awaited by the generator itself.
  'stateful sync generator': (out) => text(pull(from('a'), {
    *transform() { yield out(); },
  })),
  // An async iterator whose results hold the values as they are.
  'stateful async iterator': (out) => text(pull(from('a'), {
    transform() {
      let done = false;
      return {
        [Symbol.asyncIterator]() { return this; },
        async next() {
          if (done) return { done: true, value: undefined };
          done = true;
          return { done: false, value: out() };
        },
      };
    },
  })),
  'stateless flush': (out) =>
    text(pull(from('a'), (chunks) => (chunks === null ? out() : null))),
  'pipeTo': async (out) => {
    const chunks = [];
    await pipeTo(from('a'), (batch) => (batch === null ? null : out()), {
      write(chunk) { chunks.push(chunk); },
      writev(batch) { chunks.push(...batch); },
    });
    return decode(chunks);
  },
  'push': async (out) => {
    const { writer, readable } =
      push((batch) => (batch === null ? null : out()));
    const result = text(readable);
    await writer.write('a');
    await writer.end();
    return result;
  },
  'share': (out) => {
    const shared = share(from('a'));
    return text(shared.pull((batch) => (batch === null ? null : out())));
  },
};

const syncModes = {
  'stateless': (out) =>
    textSync(pullSync(fromSync('a'),
                      (chunks) => (chunks === null ? null : out()))),
  'stateful': (out) => textSync(pullSync(fromSync('a'), {
    *transform(source) {
      for (const chunks of source) {
        if (chunks !== null) yield out();
      }
    },
  })),
  'stateless flush': (out) =>
    textSync(pullSync(fromSync('a'),
                      (chunks) => (chunks === null ? out() : null))),
  'pipeToSync': (out) => {
    const chunks = [];
    pipeToSync(fromSync('a'), (batch) => (batch === null ? null : out()), {
      writeSync(chunk) { chunks.push(chunk); return true; },
      writevSync(batch) { chunks.push(...batch); return true; },
    });
    return decode(chunks);
  },
};

// A chain of `n` toStreamable conversions ending with 'x'.
function chain(n, symbol = toStreamable) {
  let value = 'x';
  for (let i = 0; i < n; i++) {
    const next = value;
    value = { [symbol]() { return next; } };
  }
  return value;
}

// Values that normalize to 'xyz' in both async and sync pipelines.
const syncValues = {
  'toStreamable': () => ({ [toStreamable]() { return 'xyz'; } }),
  'toStreamable in an array': () =>
    ['x', { [toStreamable]() { return ['y', 'z']; } }],
  'toStreamable returning a toStreamable': () =>
    ({ [toStreamable]() { return { [toStreamable]() { return 'xyz'; } }; } }),
  'toStreamable over an iterator': () =>
    ({ *[Symbol.iterator]() { yield 'no'; }, [toStreamable]() { return 'xyz'; } }),
  'nested arrays': () => [['x'], [['y']], new TextEncoder().encode('z')],
  'generator': () => (function*() { yield 'x'; yield ['y', 'z']; })(),
  'String object': () => new String('xyz'),
  '100 conversions': () => {
    const value = chain(100);
    return [value, 'yz'];
  },
};

// Values that normalize to 'xyz' in async pipelines only.
const asyncValues = {
  'toAsyncStreamable': () => ({ [toAsyncStreamable]() { return 'xyz'; } }),
  'toAsyncStreamable returning a promise': () =>
    ({ async [toAsyncStreamable]() { return ['x', 'yz']; } }),
  'toAsyncStreamable over toStreamable': () => ({
    [toAsyncStreamable]() { return 'xyz'; },
    [toStreamable]() { return 'no'; },
  }),
  'nested promise': () => [Promise.resolve('x'), 'y', Promise.resolve('z')],
  'nested promise of an array': () => ['x', Promise.resolve(['y', 'z'])],
  'promise in a generator': () =>
    (function*() { yield 'x'; yield Promise.resolve('yz'); })(),
  'nested async generator': () =>
    ['x', (async function*() { yield 'y'; yield Promise.resolve('z'); })()],
  'async generator': () =>
    (async function*() { yield 'x'; yield ['y', Promise.resolve('z')]; })(),
  'toStreamable returning a promise': () =>
    ({ [toStreamable]() { return Promise.resolve('xyz'); } }),
  'promise': () => Promise.resolve(['x', 'y', 'z']),
  '100 async conversions': () => [chain(100, toAsyncStreamable), 'yz'],
};

// Values that are rejected with a TypeError in sync pipelines.
const asyncOnlyValues = {
  'toAsyncStreamable': asyncValues.toAsyncStreamable,
  'nested promise': asyncValues['nested promise'],
  'nested async generator': asyncValues['nested async generator'],
  'promise in a generator': asyncValues['promise in a generator'],
  'toStreamable returning a promise':
    asyncValues['toStreamable returning a promise'],
  'promise': () => Promise.resolve('xyz'),
  'async generator': asyncValues['async generator'],
};

// Values that are invalid in both async and sync pipelines.
const invalidValues = {
  'nested null': () => ['x', null],
  'nested undefined': () => ['x', undefined],
  'number': () => 1,
  'nested number': () => ['x', 1],
  'toStreamable returning null': () => ({ [toStreamable]() { return null; } }),
  'toStreamable returning undefined': () => ({ [toStreamable]() {} }),
  'non-callable toStreamable': () => ({ [toStreamable]: 'xyz' }),
};

async function testAsyncValues() {
  for (const mode in asyncModes) {
    const run = asyncModes[mode];
    for (const name in syncValues) {
      assert.strictEqual(await run(syncValues[name]), 'xyz', `${mode}: ${name}`);
    }
    for (const name in asyncValues) {
      assert.strictEqual(await run(asyncValues[name]), 'xyz', `${mode}: ${name}`);
    }
  }
}

function testSyncValues() {
  for (const mode in syncModes) {
    const run = syncModes[mode];
    for (const name in syncValues) {
      assert.strictEqual(run(syncValues[name]), 'xyz', `${mode}: ${name}`);
    }
  }
}

// In a sync pipeline, promises, async iterables and toAsyncStreamable-only
// objects are rejected as fromSync() rejects them.
function testSyncRejectsAsyncValues() {
  for (const mode in syncModes) {
    const run = syncModes[mode];
    for (const name in asyncOnlyValues) {
      // fromSync() rejects the same values.
      assert.throws(() => textSync(fromSync([asyncOnlyValues[name]()])),
                    { name: 'TypeError' }, name);
      assert.throws(() => run(asyncOnlyValues[name]),
                    { code: 'ERR_INVALID_ARG_TYPE', name: 'TypeError' },
                    `${mode}: ${name}`);
    }
  }
}

async function testInvalidValues() {
  for (const mode in asyncModes) {
    for (const name in invalidValues) {
      await assert.rejects(asyncModes[mode](invalidValues[name]),
                           { code: 'ERR_INVALID_ARG_TYPE', name: 'TypeError' },
                           `${mode}: ${name}`);
    }
  }
  for (const mode in syncModes) {
    for (const name in invalidValues) {
      assert.throws(() => syncModes[mode](invalidValues[name]),
                    { code: 'ERR_INVALID_ARG_TYPE', name: 'TypeError' },
                    `${mode}: ${name}`);
    }
  }
}

// A promise resolving to null, from a stateless transform or yielded by a
// stateful one, is no output; a nested null is an error (see above).
async function testPromiseOfNull() {
  for (const mode of ['async stateless', 'stateful sync generator',
                      'stateful async iterator', 'stateless']) {
    assert.strictEqual(await asyncModes[mode](() => Promise.resolve(null)), '',
                       mode);
  }
}

// More than 100 protocol conversions one after the other are a RangeError.
async function testDepthBound() {
  const error = { code: 'ERR_INVALID_ARG_VALUE', name: 'RangeError' };
  const self = () => {
    const value = { [toStreamable]() { return value; } };
    return value;
  };
  const asyncSelf = () => {
    const value = { [toAsyncStreamable]() { return value; } };
    return value;
  };
  for (const mode in asyncModes) {
    await assert.rejects(asyncModes[mode](self), error, mode);
    await assert.rejects(asyncModes[mode](asyncSelf), error, mode);
    await assert.rejects(asyncModes[mode](() => chain(101)), error, mode);
    await assert.rejects(asyncModes[mode](() => ['x', chain(101)]), error,
                         mode);
    await assert.rejects(
      asyncModes[mode](() => chain(101, toAsyncStreamable)), error, mode);
  }
  for (const mode in syncModes) {
    assert.throws(() => syncModes[mode](self), error, mode);
    assert.throws(() => syncModes[mode](() => chain(101)), error, mode);
    assert.throws(() => syncModes[mode](() => ['x', chain(101)]), error,
                  mode);
  }
}

// Change the buffers given as transform output, and check that `chunks`, the
// output, holds a copy of their bytes as they were.
function checkCopied(chunks, buffers, label) {
  assert.ok(buffers.length > 0, label);
  for (const buffer of buffers) new Uint8Array(buffer).fill(0x41);
  assert.strictEqual(decode(chunks), 'xyz', label);
  for (const chunk of chunks) {
    assert.ok(chunk instanceof Uint8Array, label);
    assert.ok(chunk.buffer instanceof ArrayBuffer, label);
    assert.strictEqual(chunk.buffer.resizable, false, label);
  }
}

// Shared and resizable memory in transform output is copied when the output
// is normalized: changing it afterwards does not change the data.
async function testSharedAndResizableMemoryCopied() {
  const makers = {
    'SharedArrayBuffer': () => new SharedArrayBuffer(3),
    'resizable ArrayBuffer': () => new ArrayBuffer(3, { maxByteLength: 8 }),
  };
  for (const kind in makers) {
    const shapes = {
      'buffer': (buffer) => buffer,
      'Uint8Array': (buffer) => new Uint8Array(buffer),
      'batch': (buffer) => [new Uint8Array(buffer)],
      'DataView in an array': (buffer) => ['', new DataView(buffer)],
      'toStreamable': (buffer) =>
        ({ [toStreamable]() { return new Uint8Array(buffer); } }),
      'generator': (buffer) =>
        (function*() { yield new Uint8Array(buffer); })(),
    };
    for (const shape in shapes) {
      const label = `${kind}, ${shape}`;
      const out = (buffers) => () => {
        const buffer = makers[kind]();
        new Uint8Array(buffer).set([0x78, 0x79, 0x7a]);
        buffers.push(buffer);
        return shapes[shape](buffer);
      };

      // Async: stateless and stateful.
      for (const transform of [
        (out) => (chunks) => (chunks === null ? null : out()),
        (out) => async (chunks) => (chunks === null ? null : out()),
        (out) => ({
          async *transform(source) {
            for await (const chunks of source) {
              if (chunks !== null) yield out();
            }
          },
        }),
      ]) {
        const buffers = [];
        const chunks = [];
        for await (const batch of pull(from('a'), transform(out(buffers)))) {
          chunks.push(...batch);
        }
        checkCopied(chunks, buffers, label);
      }

      // Sync: stateless and stateful.
      for (const transform of [
        (out) => (chunks) => (chunks === null ? null : out()),
        (out) => ({
          *transform(source) {
            for (const chunks of source) {
              if (chunks !== null) yield out();
            }
          },
        }),
      ]) {
        const buffers = [];
        const chunks = [];
        for (const batch of pullSync(fromSync('a'), transform(out(buffers)))) {
          chunks.push(...batch);
        }
        checkCopied(chunks, buffers, label);
      }
    }
  }
}

// The output of a stateless transform is normalized before it is passed to
// the next transform of the pipeline.
async function testIntermediateOutputNormalized() {
  const seen = [];
  const record = (chunks) => {
    if (chunks !== null) seen.push(chunks);
    return chunks;
  };
  const tx = (chunks) => (chunks === null ? null :
    [{ [toStreamable]() { return 'x'; } }, Promise.resolve('y')]);
  assert.strictEqual(await text(pull(from('a'), tx, record)), 'xy');
  assert.strictEqual(seen.length, 1);
  assert.ok(Array.isArray(seen[0]));
  assert.strictEqual(decode(seen[0]), 'xy');
  for (const chunk of seen[0]) assert.ok(chunk instanceof Uint8Array);

  seen.length = 0;
  const syncTx = (chunks) => (chunks === null ? null :
    [{ [toStreamable]() { return 'x'; } }, 'y']);
  assert.strictEqual(textSync(pullSync(fromSync('a'), syncTx, record)), 'xy');
  assert.strictEqual(seen.length, 1);
  assert.strictEqual(decode(seen[0]), 'xy');
}

// An error normalizing the output closes the iterators being read: nested
// iterables, the stateful transform, and the source.
async function testErrorClosesIterators() {
  // Nested generator (async pipeline).
  {
    let closed = 0;
    function* nested() {
      try {
        yield 'x';
        yield null;
      } finally {
        closed++;
      }
    }
    await assert.rejects(
      text(pull(from('a'), (chunks) => (chunks === null ? null : [nested()]))),
      { code: 'ERR_INVALID_ARG_TYPE' });
    await assert.rejects(
      text(pull(from('a'), (chunks) => (chunks === null ? null : nested()))),
      { code: 'ERR_INVALID_ARG_TYPE' });
    assert.strictEqual(closed, 2);
  }

  // Nested async generator, and a rejected nested promise.
  {
    let closed = 0;
    async function* nested() {
      try {
        yield 'x';
        yield Promise.reject(new Error('nested boom'));
      } finally {
        closed++;
      }
    }
    await assert.rejects(
      text(pull(from('a'), (chunks) => (chunks === null ? null : ['', nested()]))),
      { message: 'nested boom' });
    assert.strictEqual(closed, 1);
    await assert.rejects(
      text(pull(from('a'), (chunks) => (chunks === null ? null :
        ['x', Promise.reject(new Error('promise boom'))]))),
      { message: 'promise boom' });
  }

  // A stateful transform is closed when a value it yields is invalid.
  {
    let closed = false;
    const tx = {
      async *transform(source) {
        try {
          for await (const chunks of source) {
            if (chunks !== null) yield [Promise.resolve('x'), null];
          }
        } finally {
          closed = true;
        }
      },
    };
    await assert.rejects(text(pull(from('a'), tx)),
                         { code: 'ERR_INVALID_ARG_TYPE' });
    assert.strictEqual(closed, true);
  }

  // The source is closed when a stateless transform's output is invalid.
  {
    let closed = false;
    async function* source() {
      try {
        yield 'a';
        yield 'b';
      } finally {
        closed = true;
      }
    }
    await assert.rejects(
      text(pull(source(), (chunks) => (chunks === null ? null :
        [Promise.resolve('x'), 1]))),
      { code: 'ERR_INVALID_ARG_TYPE' });
    assert.strictEqual(closed, true);
  }

  // Sync: the stateful transform and the source are closed.
  {
    let transformClosed = false;
    let sourceClosed = false;
    function* source() {
      try {
        yield 'a';
        yield 'b';
      } finally {
        sourceClosed = true;
      }
    }
    const tx = {
      *transform(input) {
        try {
          for (const chunks of input) {
            if (chunks !== null) yield [Promise.resolve('x')];
          }
        } finally {
          transformClosed = true;
        }
      },
    };
    assert.throws(() => textSync(pullSync(source(), tx)),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    assert.strictEqual(transformClosed, true);
    assert.strictEqual(sourceClosed, true);
  }
}

// Protocol methods are called with the object as `this`, and only once.
async function testProtocolCalls() {
  function track(symbol) {
    const value = {
      receivers: [],
      [symbol]() {
        this.receivers.push(this);
        return 'xyz';
      },
    };
    return value;
  }
  for (const symbol of [toStreamable, toAsyncStreamable]) {
    const value = track(symbol);
    assert.strictEqual(await asyncModes.stateless(() => value), 'xyz');
    assert.deepStrictEqual(value.receivers, [value]);
  }
  const value = track(toStreamable);
  assert.strictEqual(syncModes.stateless(() => value), 'xyz');
  assert.deepStrictEqual(value.receivers, [value]);
}

Promise.all([
  testAsyncValues(),
  testSyncValues(),
  testSyncRejectsAsyncValues(),
  testInvalidValues(),
  testPromiseOfNull(),
  testDepthBound(),
  testSharedAndResizableMemoryCopied(),
  testIntermediateOutputNormalized(),
  testErrorClosesIterators(),
  testProtocolCalls(),
]).then(common.mustCall());

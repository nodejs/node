'use strict';

// If a stream that was created from a function is destroyed before its input
// has ended, the source of the function has to throw. If it ended normally, the
// function would take the incomplete input for complete.

const common = require('../common');
const assert = require('assert');
const {
  compose,
  Duplex,
  PassThrough,
  pipeline,
  Readable,
  Transform,
} = require('stream');

function asyncFunction(cause) {
  const onError = common.mustCall((err) => {
    assert.strictEqual(err.name, 'AbortError');
    assert.strictEqual(err.cause, cause);
  });
  return common.mustCall(async (source) => {
    try {
      for await (const chunk of source) assert.strictEqual(`${chunk}`, 'a');
    } catch (err) {
      onError(err);
      throw err;
    }
  });
}

function asyncGenerator(cause) {
  const consume = asyncFunction(cause);
  return async function*(source) {
    yield await consume(source);
  };
}

function failOnFlush(err) {
  return new Transform({
    transform(chunk, encoding, callback) {
      callback(null, chunk);
    },
    flush(callback) {
      setImmediate(callback, err);
    },
  });
}

for (const create of [asyncFunction, asyncGenerator]) {
  // A stream before the function fails, after the function has read all chunks.
  for (const wrap of [
    Duplex.from,
    compose,
    (fn) => compose(new PassThrough(), fn),
  ]) {
    const error = new Error('boom');
    pipeline(
      Readable.from(['a']),
      failOnFlush(error),
      wrap(create(error)),
      common.mustCall((err) => {
        assert.strictEqual(err, error);
      }),
    ).resume();
  }

  {
    const error = new Error('boom');
    failOnFlush(error)
      .end('a')
      .compose(create(error))
      .on('error', common.mustCall((err) => {
        assert.strictEqual(err, error);
      }))
      .resume();
  }

  // Nothing was written yet.
  {
    const error = new Error('boom');
    const d = Duplex.from(create(error));
    d.on('error', common.mustCall((err) => {
      assert.strictEqual(err, error);
    }));
    d.on('close', common.mustCall());
    d.resume();
    setImmediate(() => d.destroy(error));
  }

  // Destroyed without an error.
  {
    const d = Duplex.from(create(null));
    d.on('error', common.mustNotCall());
    d.on('close', common.mustCall());
    d.resume();
    d.write('a', common.mustSucceed(() => d.destroy()));
  }
}

// The function still works on the last chunk.
{
  const error = new Error('boom');
  const { promise, resolve } = Promise.withResolvers();
  const d = Duplex.from(common.mustCall(async (source) => {
    await source.next();
    await promise;
    await assert.rejects(source.next(), { name: 'AbortError', cause: error })
      .then(common.mustCall());
  }));
  d.on('error', common.mustCall());
  d.on('close', common.mustCall(resolve));
  d.write('a', common.mustSucceed(() => d.destroy(error)));
}

// The generator started to read the next chunk before its yield.
{
  const error = new Error('boom');
  const d = Duplex.from(common.mustCall(async function*(source) {
    const { value } = await source.next();
    const next = assert.rejects(source.next(), { name: 'AbortError', cause: error })
      .then(common.mustCall());
    try {
      yield value;
    } finally {
      await next;
    }
  }));
  d.on('error', common.mustCall());
  d.on('data', common.mustCall(() => d.destroy(error)));
  d.write('a');
}

// Once an async function has settled, nobody handles the error of a read that
// it has left behind.
for (const wait of [() => {}, () => new Promise(setImmediate)]) {
  const leaveBehind = common.mustCall((source) => {
    Readable.from(source)
      .on('error', common.mustNotCall())
      .on('close', common.mustCall())
      .resume();
  }, 2);

  Duplex.from(async (source) => {
    leaveBehind(source);
    await wait();
  }).on('error', common.mustNotCall()).on('close', common.mustCall());

  Duplex.from(async (source) => {
    leaveBehind(source);
    await wait();
    throw new Error('boom');
  }).on('error', common.expectsError({ message: 'boom' }));
}

// The end of the input is still the end.
{
  const d = Duplex.from(common.mustCall(async function*(source) {
    let text = '';
    for await (const chunk of source) text += chunk;
    yield text;
  }));
  d.toArray().then(common.mustCall((chunks) => {
    assert.deepStrictEqual(chunks, ['ab']);
  }));
  d.write('a');
  d.end('b');
}

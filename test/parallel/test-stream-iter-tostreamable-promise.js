// Flags: --experimental-stream-iter
'use strict';

// A promise returned by a Stream.toStreamable method is rejected with a
// TypeError, at the top level of from() and also for a nested value, the
// value of an async source, and the output of a transform. A promise
// returned by Stream.toAsyncStreamable is waited for.

const common = require('../common');
const assert = require('assert');
const {
  Broadcast,
  Share,
  bytes,
  from,
  fromSync,
  merge,
  pull,
  text,
  textSync,
  toAsyncStreamable,
  toStreamable,
} = require('stream/iter');

const typeError = { name: 'TypeError', code: 'ERR_INVALID_ARG_TYPE' };

function promising() {
  return { [toStreamable]() { return Promise.resolve('hello'); } };
}

function asyncPromising() {
  return { [toAsyncStreamable]() { return Promise.resolve('hello'); } };
}

async function testFrom() {
  // At the top level, from() throws.
  assert.throws(() => from(promising()), typeError);
  await assert.rejects(text(from([promising()])), typeError);
  await assert.rejects(text(from(['a', [promising()]])), typeError);
  await assert.rejects(text(from((function*() { yield promising(); })())),
                       typeError);
  await assert.rejects(
    text(from((async function*() { yield promising(); })())), typeError);
  await assert.rejects(
    text(from((async function*() { yield ['a', promising()]; })())),
    typeError);
  // Through a toStreamable or toAsyncStreamable conversion.
  await assert.rejects(
    text(from([{ [toStreamable]() { return [promising()]; } }])), typeError);
  await assert.rejects(
    text(from({ [toAsyncStreamable]() { return [promising()]; } })),
    typeError);
}

async function testTransformOutput() {
  const transforms = {
    'stateless': () => promising(),
    'async stateless': async () => promising(),
    'stateless nested': () => ['a', promising()],
    'stateful': {
      async *transform(source) {
        for await (const batch of source) {
          if (batch !== null) yield promising();
        }
      },
    },
  };
  for (const name in transforms) {
    await assert.rejects(text(pull(from('x'), transforms[name])), typeError,
                         name);
  }
}

async function testOtherConsumers() {
  await assert.rejects(bytes(merge(from([promising()]), from('x'))),
                       typeError);
  const { broadcast } = Broadcast.from([promising()]);
  await assert.rejects(text(broadcast.push()), typeError);
  const share = Share.from([promising()]);
  await assert.rejects(text(share.pull()), typeError);
}

// toAsyncStreamable may return a promise, also when nested.
async function testToAsyncStreamablePromise() {
  assert.strictEqual(await text(from(asyncPromising())), 'hello');
  assert.strictEqual(
    await text(from((async function*() { yield [asyncPromising(), '!']; })())),
    'hello!');
  assert.strictEqual(
    await text(pull(from('x'), (b) => (b === null ? null : [asyncPromising()]))),
    'hello');
}

// A toStreamable method returning a value that is not a promise is still
// accepted when nested.
async function testToStreamableValue() {
  const value = { [toStreamable]() { return ['hel', 'lo']; } };
  assert.strictEqual(await text(from([value])), 'hello');
  assert.strictEqual(
    await text(pull(from('x'), (b) => (b === null ? null : value))), 'hello');
}

// A promise is rejected even if it is also iterable, at the top level and
// nested, for from() and fromSync().
async function testIterablePromise() {
  const iterablePromise = () => {
    const promise = Promise.resolve('z');
    promise[Symbol.iterator] = function*() { yield 'it'; };
    return promise;
  };
  const value = () => ({ [toStreamable]: iterablePromise });
  assert.throws(() => from(value()), typeError);
  await assert.rejects(text(from([value()])), typeError);
  assert.throws(() => textSync(fromSync(value())), typeError);
  assert.throws(() => textSync(fromSync([value()])), typeError);
}

Promise.all([
  testFrom(),
  testIterablePromise(),
  testTransformOutput(),
  testOtherConsumers(),
  testToAsyncStreamablePromise(),
  testToStreamableValue(),
]).then(common.mustCall());

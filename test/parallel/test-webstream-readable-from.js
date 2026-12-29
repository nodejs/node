'use strict';

const common = require('../common');
const assert = require('node:assert');

assert.throws(
  () => ReadableStream.from({}),
  { code: 'ERR_ARG_NOT_ITERABLE', name: 'TypeError' },
);

const invalidIterators = [
  { [Symbol.iterator]: () => 42 },
  { [Symbol.asyncIterator]: () => 42 },
];

for (const iterable of invalidIterators) {
  assert.throws(
    () => ReadableStream.from(iterable),
    { code: 'ERR_INVALID_STATE', name: 'TypeError' },
  );
}

function functionIterator() {}

// doesNotThrow
ReadableStream.from({
  [Symbol.iterator]: () => functionIterator,
});

const nextResult = Object.assign(() => {}, { done: false, value: 'chunk' });
const returnResult = Object.assign(() => {}, { done: true });
const callableResults = [
  {
    [Symbol.iterator]: () => ({
      next: () => nextResult,
      return: () => returnResult,
    }),
  },
  {
    [Symbol.asyncIterator]: () => ({
      async next() { return nextResult; },
      async return() { return returnResult; },
    }),
  },
];

for (const iterable of callableResults) {
  const reader = ReadableStream.from(iterable).getReader();
  reader.read().then(common.mustCall((result) => {
    assert.deepStrictEqual(result, { done: false, value: 'chunk' });
  }));
  ReadableStream.from(iterable).cancel().then(common.mustCall());
}

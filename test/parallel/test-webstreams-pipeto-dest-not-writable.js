'use strict';

// pipeTo() must not read from the source when the destination cannot
// accept chunks anymore (closed, closing, erroring or errored). With
// preventCancel the source stays usable after pipeTo() rejects, so every
// chunk must still be in it.

const common = require('../common');
const assert = require('assert');
const { setImmediate: tick } = require('timers/promises');
const { ReadableStream, WritableStream } = require('stream/web');

const chunks = ['a', 'b', 'c'];

const sources = {
  default(pull) {
    return new ReadableStream({
      start(controller) {
        for (const chunk of chunks)
          controller.enqueue(chunk);
      },
      pull,
    }, { highWaterMark: 10 });
  },
  bytes(pull) {
    return new ReadableStream({
      type: 'bytes',
      start(controller) {
        for (const chunk of chunks)
          controller.enqueue(new TextEncoder().encode(chunk));
      },
      pull,
    }, { highWaterMark: 10 });
  },
};

// Each of these returns a destination that cannot accept chunks anymore,
// what pipeTo() must reject with, and optionally a function that lets the
// destination finish closing or erroring.

async function closedDest() {
  const dest = new WritableStream();
  await dest.close();
  return { dest, expected: { name: 'TypeError', code: 'ERR_INVALID_STATE' } };
}

async function closingDest() {
  // The close stays queued until start() settles.
  const { promise, resolve } = Promise.withResolvers();
  const dest = new WritableStream({ start: () => promise });
  dest.close().then(common.mustCall());
  return {
    dest,
    expected: { name: 'TypeError', code: 'ERR_INVALID_STATE' },
    settle: resolve,
  };
}

async function erroredDest() {
  const error = new Error('boom');
  const dest = new WritableStream({
    start(controller) {
      controller.error(error);
    },
  });
  // Let the stream go from "erroring" to "errored".
  await tick();
  return { dest, expected: error };
}

async function erroringDest() {
  // Aborting while a write is in flight leaves the stream "erroring"
  // until that write settles. The high water mark keeps room in the
  // queue, so there is no backpressure.
  const error = new Error('boom');
  const { promise, resolve } = Promise.withResolvers();
  const dest = new WritableStream({
    write: common.mustCall(() => promise),
  }, { highWaterMark: 5 });
  const writer = dest.getWriter();
  writer.write('x').then(common.mustCall());
  await tick();
  writer.abort(error).then(common.mustCall());
  writer.releaseLock();
  return { dest, expected: error, settle: resolve };
}

const destinations = {
  closed: closedDest,
  closing: closingDest,
  errored: erroredDest,
  erroring: erroringDest,
};

async function drain(source) {
  const reader = source.getReader();
  const decoder = new TextDecoder();
  const received = [];
  for (let i = 0; i < chunks.length; i++) {
    const { value, done } = await reader.read();
    assert.strictEqual(done, false);
    received.push(typeof value === 'string' ? value : decoder.decode(value));
  }
  reader.releaseLock();
  return received;
}

(async () => {
  for (const [sourceName, createSource] of Object.entries(sources)) {
    for (const [destName, createDest] of Object.entries(destinations)) {
      const message = `${sourceName} source, ${destName} destination`;

      let pulls = 0;
      const source = createSource(() => { pulls++; });
      // Let the source start and make its initial pull() call.
      await tick();
      const pullsBeforePipe = pulls;

      const { dest, expected, settle } = await createDest();
      const rejected = assert.rejects(
        source.pipeTo(dest, { preventCancel: true }), expected, message);
      // Give a pump that wrongly keeps reading the time to do so before
      // the destination is allowed to finish closing or erroring.
      await tick();
      settle?.();
      await rejected;

      assert.strictEqual(pulls, pullsBeforePipe, message);
      assert.strictEqual(source.locked, false, message);
      assert.deepStrictEqual(await drain(source), chunks, message);
    }
  }
})().then(common.mustCall());

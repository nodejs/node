// Flags: --experimental-stream-iter
'use strict';

const common = require('../common');
const assert = require('assert');
const { from, pipeTo } = require('node:stream/iter');

// A proxy around a public iterator must never get the pipe's write callbacks.
async function testWrappedSource() {
  async function* source() { yield 'x'; }
  const wrapped = new Proxy(from(source()), {
    get(target, key, receiver) {
      if (key === 'pipeTo' || (typeof key === 'symbol' && key.description === 'kPipeTo')) {
        return common.mustNotCall();
      }
      return Reflect.get(target, key, receiver);
    },
  });
  const events = [];
  const total = await pipeTo(wrapped, {
    write(chunk) { events.push(chunk[0]); },
    end() { events.push('end'); },
  });
  assert.strictEqual(total, 1);
  assert.deepStrictEqual(events, [120, 'end']);
}

// Method lookup runs user code. Never start a write with a detached view,
// even when falling back from writeSync() to a potentially blocking write.
async function testWriteGetter(length, fallback) {
  const chunks = Array.from({ length }, () => Uint8Array.of(1));
  const events = [];
  let reading = false;
  async function* source() {
    try {
      reading = true;
      yield chunks;
    } finally {
      events.push('close');
    }
  }
  await assert.rejects(pipeTo(source(), {
    writeSync: fallback ? () => false : undefined,
    get write() {
      if (reading) chunks[0].buffer.transfer();
      return common.mustNotCall();
    },
    end: common.mustNotCall(),
    fail(error) { events.push(error.code); },
  }), { code: 'ERR_INVALID_STATE' });
  assert.deepStrictEqual(events, ['close', 'ERR_INVALID_STATE']);
}

// A failed view check takes precedence over a subsequent method lookup.
async function testWritevFallback() {
  let blocked = false;
  await assert.rejects(pipeTo([Uint8Array.of(1), Uint8Array.of(2)], {
    write: common.mustNotCall(),
    writevSync(chunks) {
      chunks[0].buffer.transfer();
      blocked = true;
      return false;
    },
    get writev() {
      if (blocked) throw new Error('unexpected fallback');
      return common.mustNotCall();
    },
    fail: common.mustCall(),
    end: common.mustNotCall(),
  }), { code: 'ERR_INVALID_STATE' });
}

// Reading an element can shrink the original array. The count must match
// the bytes actually delivered to the writer.
async function testShrinkingBatch(pending) {
  const second = Uint8Array.of(2);
  const batch = [Uint8Array.of(1), second];
  let reads = 0;
  Object.defineProperty(batch, 1, {
    get() {
      if (++reads === 2) batch.length = 1;
      return second;
    },
  });
  async function* source() { yield batch; }
  const written = [];
  const total = await pipeTo(source(), {
    write(chunk) {
      written.push(...chunk);
      if (pending) return Promise.resolve();
    },
  });
  assert.strictEqual(written[0], 1);
  assert.strictEqual(total, written.length);
}

// Array.prototype.slice can expose its result through a species constructor.
// Changing that result while blocked must not replace the next chunk.
async function testPrivateSnapshot() {
  let exposed;
  class Batch extends Array {
    static get [Symbol.species]() {
      return class extends Array {
        constructor(length) {
          super(length);
          exposed = this;
        }
      };
    }
  }
  async function* source() {
    yield new Batch(Uint8Array.of(1), Uint8Array.of(2));
  }
  const written = [];
  const total = await pipeTo(source(), {
    writeSync: () => false,
    async write(chunk) {
      written.push(chunk[0]);
      await Promise.resolve();
      if (exposed) exposed[1] = Uint8Array.of(3);
    },
  });
  assert.strictEqual(total, 2);
  assert.deepStrictEqual(written, [1, 2]);
}

Promise.all([
  testWrappedSource(),
  testWriteGetter(1, true),
  testWriteGetter(2, true),
  testWriteGetter(2, false),
  testWritevFallback(),
  testShrinkingBatch(false),
  testShrinkingBatch(true),
  testPrivateSnapshot(),
]).then(common.mustCall());

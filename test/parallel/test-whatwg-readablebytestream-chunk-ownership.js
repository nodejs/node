'use strict';

// Byte streams take over the memory of the chunks they are given. Verify what
// is observable about it: the producer's buffer is detached, a buffer that
// cannot be detached is rejected without side effects, consumers never share
// memory, and no byte is lost when a chunk does not match the pending read.

const common = require('../common');
const assert = require('assert');
const { Readable } = require('stream');
const { ReadableStream } = require('stream/web');

function createByteStream(options) {
  let controller;
  const stream = new ReadableStream({
    type: 'bytes',
    start(c) { controller = c; },
    ...options,
  });
  return { stream, controller };
}

async function testChunkIsDetached() {
  const { stream, controller } = createByteStream();
  const reader = stream.getReader({ mode: 'byob' });

  const buffer = new ArrayBuffer(8);
  new Uint8Array(buffer).set([1, 2, 3, 4, 5, 6, 7, 8]);
  const read = reader.read(new Uint8Array(new ArrayBuffer(10), 2, 6));
  controller.enqueue(new Uint8Array(buffer, 3, 4));
  assert.strictEqual(buffer.detached, true);

  const { value, done } = await read;
  assert.strictEqual(done, false);
  assert.deepStrictEqual(value, new Uint8Array([4, 5, 6, 7]));
  assert.strictEqual(value.byteOffset, 2);
  // Only the chunk is visible, not the rest of the buffer it is a view of.
  assert.deepStrictEqual(new Uint8Array(value.buffer),
                         new Uint8Array([0, 0, 4, 5, 6, 7, 0, 0, 0, 0]));
}

async function testResizableChunk() {
  const { stream, controller } = createByteStream();
  const reader = stream.getReader({ mode: 'byob' });

  const buffer = new ArrayBuffer(3, { maxByteLength: 16 });
  new Uint8Array(buffer).set([1, 2, 3]);
  const read = reader.read(new Uint8Array(4));
  controller.enqueue(new Uint8Array(buffer));
  assert.strictEqual(buffer.detached, true);
  assert.deepStrictEqual((await read).value, new Uint8Array([1, 2, 3]));
}

async function testNonDetachableChunk() {
  const { stream, controller } = createByteStream();
  const reader = stream.getReader({ mode: 'byob' });

  // The memory of the Buffer pool is shared and cannot be detached.
  const pooled = Buffer.from('pooled');
  const memory = new WebAssembly.Memory({ initial: 1 });
  const read = reader.read(new Uint8Array(8));
  const { view } = controller.byobRequest;
  for (const chunk of [pooled, new Uint8Array(memory.buffer, 0, 4)]) {
    assert.throws(() => controller.enqueue(chunk), { name: 'TypeError' });
    assert.strictEqual(chunk.buffer.detached, false);
  }
  assert.strictEqual(pooled.toString(), 'pooled');
  // The pending read is unaffected.
  assert.strictEqual(controller.byobRequest.view, view);
  assert.deepStrictEqual(view, new Uint8Array(8));
  controller.enqueue(new Uint8Array([1, 2]));
  assert.deepStrictEqual((await read).value, new Uint8Array([1, 2]));
}

async function testPartialFill() {
  const { stream, controller } = createByteStream();
  const reader = stream.getReader({ mode: 'byob' });

  const read = reader.read(new Uint8Array(8), { min: 5 });
  const { byobRequest } = controller;
  const { view } = byobRequest;
  controller.enqueue(new Uint8Array([1, 2]));
  // The view that was exposed to the source is gone.
  assert.strictEqual(view.buffer.detached, true);
  assert.strictEqual(byobRequest.view, null);

  assert.strictEqual(controller.byobRequest.view.byteOffset, 2);
  assert.strictEqual(controller.byobRequest.view.byteLength, 6);
  controller.enqueue(new Uint8Array([3, 4]));
  controller.enqueue(new Uint8Array([5, 6]));
  assert.deepStrictEqual((await read).value,
                         new Uint8Array([1, 2, 3, 4, 5, 6]));
}

async function testRemainderIsQueued() {
  const { stream, controller } = createByteStream();
  const reader = stream.getReader({ mode: 'byob' });

  // Not a multiple of the element size.
  const read1 = reader.read(new Uint16Array(4));
  controller.enqueue(new Uint8Array([1, 1, 2, 2, 3]));
  assert.deepStrictEqual((await read1).value, new Uint16Array([0x101, 0x202]));

  // Larger than the view, and served from the queue afterwards.
  const read2 = reader.read(new Uint8Array(3));
  assert.deepStrictEqual((await read2).value, new Uint8Array([3]));
  const read3 = reader.read(new Uint8Array(3));
  controller.enqueue(new Uint8Array([4, 5, 6, 7, 8]));
  assert.deepStrictEqual((await read3).value, new Uint8Array([4, 5, 6]));
  controller.enqueue(new Uint8Array([9]));
  const read4 = reader.read(new Uint8Array(8));
  assert.deepStrictEqual((await read4).value, new Uint8Array([7, 8, 9]));
}

async function testEnqueueOfRequestView() {
  const { stream, controller } = createByteStream();
  const reader = stream.getReader({ mode: 'byob' });

  reader.read(new Uint8Array(4)).then(common.mustNotCall('never settling promise'));
  const { view } = controller.byobRequest;
  assert.throws(() => controller.enqueue(view), {
    code: 'ERR_INVALID_STATE',
    name: 'TypeError',
  });
  assert.strictEqual(view.buffer.detached, true);
}

async function testTeeBranchesDoNotShareMemory() {
  for (const mode of [undefined, 'byob']) {
    const { stream, controller } = createByteStream();
    const [branch1, branch2] = stream.tee();
    const reader1 = branch1.getReader({ mode });
    const reader2 = branch2.getReader();
    const reads = Promise.all([
      reader1.read(new Uint8Array(4)),
      reader2.read(),
    ]);

    const buffer = new ArrayBuffer(8);
    new Uint8Array(buffer).set([0, 0, 1, 2, 3, 0, 0, 0]);
    controller.enqueue(new Uint8Array(buffer, 2, 3));
    assert.strictEqual(buffer.detached, true);

    const [{ value: value1 }, { value: value2 }] = await reads;
    assert.deepStrictEqual(value1, new Uint8Array([1, 2, 3]));
    assert.deepStrictEqual(value2, new Uint8Array([1, 2, 3]));
    assert.notStrictEqual(value1.buffer, value2.buffer);
    value1.fill(9);
    assert.deepStrictEqual(value2, new Uint8Array([1, 2, 3]));
    // Each consumer can take over the memory of its chunk.
    structuredClone(value1, { transfer: [value1.buffer] });
    assert.deepStrictEqual(value2, new Uint8Array([1, 2, 3]));
  }
}

// The spec's CloneArrayBuffer does not use the species constructor.
async function testTeeIgnoresSpecies() {
  const descriptor =
    Object.getOwnPropertyDescriptor(ArrayBuffer, Symbol.species);
  Object.defineProperty(ArrayBuffer, Symbol.species, {
    configurable: true,
    get: common.mustNotCall('ArrayBuffer[Symbol.species]'),
  });
  try {
    const { stream, controller } = createByteStream();
    const readers = stream.tee().map((branch) => branch.getReader());
    const reads = Promise.all(readers.map((reader) => reader.read()));
    controller.enqueue(new Uint8Array([1, 2, 3]));
    for (const { value } of await reads)
      assert.deepStrictEqual(value, new Uint8Array([1, 2, 3]));
  } finally {
    Object.defineProperty(ArrayBuffer, Symbol.species, descriptor);
  }
}

async function testReadableToWeb() {
  for (const mode of [undefined, 'byob']) {
    const shared = Buffer.alloc(4, 1);
    const reader = Readable.toWeb(new Readable({
      read() {
        this.push(shared);
        this.push(Buffer.from('pool'));
        this.push(null);
      },
    }), { type: 'bytes' }).getReader({ mode });

    const values = [];
    for (;;) {
      const { value, done } = await reader.read(new Uint8Array(4));
      if (done) break;
      values.push(Buffer.from(value).toString('latin1'));
      value.fill(0);
      structuredClone(value, { transfer: [value.buffer] });
    }
    assert.deepStrictEqual(values, ['\x01\x01\x01\x01', 'pool']);
    // The stream never hands out the memory of the Readable.
    assert.strictEqual(shared.buffer.detached, false);
    assert.deepStrictEqual(shared, Buffer.alloc(4, 1));
  }
}

(async () => {
  await testChunkIsDetached();
  await testResizableChunk();
  await testNonDetachableChunk();
  await testPartialFill();
  await testRemainderIsQueued();
  await testEnqueueOfRequestView();
  await testTeeBranchesDoNotShareMemory();
  await testReadableToWeb();
  await testTeeIgnoresSpecies();
})().then(common.mustCall());

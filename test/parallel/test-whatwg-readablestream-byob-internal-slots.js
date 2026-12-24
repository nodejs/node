'use strict';
const common = require('../common');
const assert = require('node:assert');

// Views passed to the BYOB APIs must be inspected through their internal
// slots, regardless of own properties or of the prototype they have.
// Refs: https://github.com/nodejs/node/issues/68567

const typedArrays = [
  Int8Array,
  Uint8Array,
  Uint8ClampedArray,
  Int16Array,
  Uint16Array,
  Int32Array,
  Uint32Array,
  Float16Array,
  Float32Array,
  Float64Array,
  BigInt64Array,
  BigUint64Array,
];

function overrideProperties(view) {
  for (const name of ['buffer', 'byteLength', 'byteOffset', 'constructor', 'length']) {
    Object.defineProperty(view, name, {
      get: common.mustNotCall(`get ${name}`),
    });
  }
  return view;
}

function removePrototype(view) {
  return Object.setPrototypeOf(view, null);
}

function createReader(close = false) {
  return new ReadableStream({
    type: 'bytes',
    start(controller) {
      if (close)
        controller.close();
      else
        controller.enqueue(new Uint8Array(16).fill(1));
    },
  }).getReader({ mode: 'byob' });
}

async function testRead(ctor, tamper) {
  const elementSize = ctor.BYTES_PER_ELEMENT ?? 1;
  const createView = () => tamper(new ctor(new ArrayBuffer(24), 8, 8 / elementSize));

  {
    const { value, done } = await createReader().read(createView());
    assert.strictEqual(done, false);
    assert.strictEqual(Object.getPrototypeOf(value), ctor.prototype);
    assert.strictEqual(value.byteOffset, 8);
    assert.strictEqual(value.byteLength, 8);
    assert.deepStrictEqual(
      new Uint8Array(value.buffer),
      new Uint8Array(24).fill(1, 8, 16),
    );
  }

  {
    const { value, done } = await createReader(true).read(createView());
    assert.strictEqual(done, true);
    assert.strictEqual(Object.getPrototypeOf(value), ctor.prototype);
    assert.strictEqual(value.byteLength, 0);
  }
}

async function testRespondWithNewView(tamper) {
  const reader = new ReadableStream({
    type: 'bytes',
    pull: common.mustCall((controller) => {
      const { buffer, byteOffset } = controller.byobRequest.view;
      const view = new Uint8Array(buffer, byteOffset, 2).fill(1);
      controller.byobRequest.respondWithNewView(tamper(view));
    }),
  }).getReader({ mode: 'byob' });

  const { value, done } = await reader.read(new Uint8Array(new ArrayBuffer(8), 2, 4));
  assert.strictEqual(done, false);
  assert.strictEqual(value.byteOffset, 2);
  assert.deepStrictEqual(value, new Uint8Array([1, 1]));
}

async function testSubclasses() {
  class CustomUint8Array extends Uint8Array {}
  const { value } = await createReader().read(new CustomUint8Array(4));
  assert.strictEqual(Object.getPrototypeOf(value), Uint8Array.prototype);

  // As an extension to the spec, reading into a Buffer produces a Buffer.
  for (const close of [false, true]) {
    const { value } = await createReader(close).read(Buffer.alloc(4));
    assert.strictEqual(Object.getPrototypeOf(value), Buffer.prototype);
    assert.strictEqual(value.length, close ? 0 : 4);
  }
}

(async () => {
  for (const tamper of [overrideProperties, removePrototype]) {
    for (const ctor of [DataView, ...typedArrays])
      await testRead(ctor, tamper);
    await testRespondWithNewView(tamper);
  }
  await testSubclasses();
})().then(common.mustCall());

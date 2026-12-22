// Flags: --allow-natives-syntax
'use strict';

// The hash functions must only depend on the actual contents of their
// arguments, not on properties or prototypes that user code can replace.

const common = require('../common');
const assert = require('assert');
const { Buffer, rapidHash, sipHash13, sipHash24 } = require('buffer');

const seed = 0xfedcba9876543211n;
const bytes = Array.from({ length: 16 }, (_, i) => i * 3 + 1);
const key = Buffer.from(Array.from({ length: 16 }, (_, i) => i));

function callRapidHash(input, seed) {
  return rapidHash(input, seed);
}

function callSipHash13(input, key) {
  return sipHash13(input, key);
}

function callSipHash24(input, key) {
  return sipHash24(input, key);
}

const expectedRapid = callRapidHash(Buffer.from(bytes), seed);
const emptyRapid = callRapidHash('', seed);
const helloRapid = callRapidHash('hello', seed);

// The SipHash variant that is being tested, and its expected results.
let callSipHash, expectedSip, expectedKeyedByBytes, emptySip, helloSip;

const invalidInput = { code: 'ERR_INVALID_ARG_TYPE', message: /"input"/ };
const invalidKey = { code: 'ERR_INVALID_ARG_TYPE', message: /"key"/ };
const invalidKeyLength = { code: 'ERR_INVALID_ARG_VALUE' };

// Checks that `value` is treated as the 16 bytes that it contains, both as the
// input and as the key.
function assertUsesContents(value) {
  assert.strictEqual(callRapidHash(value, seed), expectedRapid);
  assert.strictEqual(callSipHash(value, key), expectedSip);
  assert.strictEqual(callSipHash('hello', value), expectedKeyedByBytes);
}

function assertRejected(value) {
  assert.throws(() => callRapidHash(value, seed), invalidInput);
  assert.throws(() => callSipHash(value, key), invalidInput);
  assert.throws(() => callSipHash('hello', value), invalidKey);
}

// Runs `fn` with properties of `target` replaced.
function withReplaced(target, descriptors, fn) {
  const names = Reflect.ownKeys(descriptors);
  const originals = names.map((name) =>
    Reflect.getOwnPropertyDescriptor(target, name));
  names.forEach((name) => {
    Object.defineProperty(target, name, {
      __proto__: null, configurable: true, ...descriptors[name],
    });
  });
  try {
    fn();
  } finally {
    names.forEach((name, i) => {
      if (originals[i] === undefined) delete target[name];
      else Object.defineProperty(target, name, originals[i]);
    });
  }
}

const TypedArray = Object.getPrototypeOf(Uint8Array);
const views = [
  () => Buffer.from(bytes),
  () => new Uint8Array(bytes),
  () => new Uint16Array(new Uint8Array(bytes).buffer),
  () => new BigUint64Array(new Uint8Array(bytes).buffer),
  // With an offset, and with bytes on both sides that must not be read.
  () => new Uint8Array([255, ...bytes, 255]).subarray(1, 17),
];
const buffers = [
  () => new Uint8Array(bytes).buffer,
  () => {
    const shared = new SharedArrayBuffer(16);
    new Uint8Array(shared).set(bytes);
    return shared;
  },
];

function runTests(variant) {
  callSipHash = variant;
  expectedSip = callSipHash(Buffer.from(bytes), key);
  expectedKeyedByBytes = callSipHash('hello', Buffer.from(bytes));
  emptySip = callSipHash('', key);
  helloSip = callSipHash('hello', key);

  // Own properties that misreport the size or the location of the contents.
  for (const create of [...views, ...buffers]) {
    for (const size of [0, 1, 8, 15, 17, 2 ** 31, 2 ** 53, -1, NaN, '16', null]) {
      const value = create();
      for (const name of ['length', 'byteLength', 'byteOffset', 'maxByteLength']) {
        Object.defineProperty(value, name, { __proto__: null, value: size });
      }
      Object.defineProperty(value, 'buffer', {
        __proto__: null, value: new ArrayBuffer(4),
      });
      assertUsesContents(value);
    }
  }

  // A key with the wrong size is rejected even if it claims to be 16 bytes.
  for (const size of [0, 8, 15, 17, 32]) {
    const { buffer } = new Uint8Array(size);
    for (const value of [Buffer.alloc(size), new Uint8Array(size), buffer]) {
      Object.defineProperty(value, 'length', { __proto__: null, value: 16 });
      Object.defineProperty(value, 'byteLength', { __proto__: null, value: 16 });
      assert.throws(() => callSipHash('hello', value), invalidKeyLength);
    }
  }

  // Own accessors are never called, including those for conversions.
  for (const create of [...views, ...buffers]) {
    const value = create();
    for (const name of [
      'length', 'byteLength', 'byteOffset', 'buffer', 'constructor', 'toString',
      'valueOf', 'slice', 'subarray', Symbol.toStringTag, Symbol.toPrimitive,
      Symbol.iterator, Symbol.species,
    ]) {
      Object.defineProperty(value, name, {
        __proto__: null, get: common.mustNotCall(`own ${String(name)}`),
      });
    }
    assertUsesContents(value);
  }

  // Subclasses that override the getters.
  {
    class LyingArray extends Uint8Array {
      get length() { return 1; }
      get byteLength() { return 1; }
      get byteOffset() { return 8; }
      get buffer() { return new ArrayBuffer(1); }
      get [Symbol.toStringTag]() { return 'NotATypedArray'; }
    }
    class LyingArrayBuffer extends ArrayBuffer {
      get byteLength() { return 1; }
      get [Symbol.toStringTag]() { return 'NotAnArrayBuffer'; }
    }
    assertUsesContents(new LyingArray(bytes));
    const buffer = new LyingArrayBuffer(16);
    new Uint8Array(buffer).set(bytes);
    assertUsesContents(buffer);
  }

  // Changed prototypes.
  for (const create of [...views, ...buffers]) {
    for (const prototype of [
      null, {}, Array.prototype, String.prototype, DataView.prototype,
      new Proxy({}, {
        get: common.mustNotCall('get trap'),
        has: common.mustNotCall('has trap'),
        getPrototypeOf: common.mustNotCall('getPrototypeOf trap'),
      }),
    ]) {
      assertUsesContents(Object.setPrototypeOf(create(), prototype));
    }
  }

  // Objects that only look like supported types.
  {
    const tagged = (tag) => ({
      __proto__: null, [Symbol.toStringTag]: tag, length: 16, byteLength: 16,
    });
    for (const value of [
      { __proto__: Uint8Array.prototype },
      { __proto__: Buffer.prototype, length: 16, byteLength: 16 },
      { __proto__: ArrayBuffer.prototype },
      { __proto__: SharedArrayBuffer.prototype },
      { __proto__: Buffer.from(bytes) },
      { __proto__: new Uint8Array(bytes).buffer },
      tagged('Uint8Array'),
      tagged('ArrayBuffer'),
      new Proxy(new Uint8Array(bytes), {}),
      new Proxy(new ArrayBuffer(16), {}),
      Object.setPrototypeOf(new DataView(new ArrayBuffer(16)), Uint8Array.prototype),
      Object.setPrototypeOf(bytes.slice(), Uint8Array.prototype),
    ]) {
      assertRejected(value);
    }
    // Objects are not converted to strings.
    const convertible = {
      toString: common.mustNotCall('toString'),
      valueOf: common.mustNotCall('valueOf'),
      [Symbol.toPrimitive]: common.mustNotCall('Symbol.toPrimitive'),
    };
    assertRejected(convertible);
    assert.throws(() => callRapidHash('hello', convertible), {
      code: 'ERR_INVALID_ARG_TYPE', message: /"seed"/,
    });
    assertRejected(new String('hello'));
    assert.throws(() => callRapidHash('hello', Object(1n)), {
      code: 'ERR_INVALID_ARG_TYPE', message: /"seed"/,
    });
  }

  // Replaced getters and methods on the built-in prototypes.
  {
    const values = [...views, ...buffers].map((create) => create());
    const replaced = (prototype, names) => [prototype, Object.fromEntries(
      names.map((name) => [name, {
        get: common.mustNotCall(`prototype ${String(name)}`),
      }]))];
    const typedArrayNames = [
      'length', 'byteLength', 'byteOffset', 'buffer', 'slice', 'subarray', 'set',
      Symbol.toStringTag, Symbol.iterator,
    ];
    for (const [prototype, descriptors] of [
      replaced(TypedArray.prototype, typedArrayNames),
      replaced(Uint8Array.prototype, typedArrayNames),
      replaced(Buffer.prototype, typedArrayNames),
      replaced(ArrayBuffer.prototype,
               ['byteLength', 'maxByteLength', 'resizable', 'detached', 'slice',
                Symbol.toStringTag]),
      replaced(SharedArrayBuffer.prototype,
               ['byteLength', 'maxByteLength', 'growable', 'slice',
                Symbol.toStringTag]),
      replaced(String.prototype,
               ['toString', 'valueOf', 'isWellFormed', 'toWellFormed',
                'charCodeAt', Symbol.iterator, Symbol.toPrimitive]),
      replaced(BigInt.prototype,
               ['toString', 'valueOf', Symbol.toStringTag, Symbol.toPrimitive]),
      replaced(Object.prototype,
               ['length', 'byteLength', 'byteOffset', 'buffer', 'seed', 'key']),
    ]) {
      const results = [];
      withReplaced(prototype, descriptors, () => {
        // Compare the results later, because assert uses these prototypes.
        for (const value of values) {
          results.push([callRapidHash(value, seed), expectedRapid]);
          results.push([callSipHash(value, key), expectedSip]);
          results.push([callSipHash('hello', value), expectedKeyedByBytes]);
        }
        results.push([callRapidHash('hello', seed), helloRapid]);
        results.push([callSipHash('hello', key), helloSip]);
      });
      for (const [actual, expected] of results) {
        assert.strictEqual(actual, expected);
      }
    }
  }

  // Replaced statics and globals.
  {
    let rapid, sip;
    withReplaced(globalThis, {
      BigInt: { value: common.mustNotCall('BigInt') },
      String: { value: common.mustNotCall('String') },
      Uint8Array: { value: common.mustNotCall('Uint8Array') },
      ArrayBuffer: { value: common.mustNotCall('ArrayBuffer') },
    }, () => {
      withReplaced(ArrayBuffer, {
        isView: { value: common.mustNotCall('ArrayBuffer.isView') },
      }, () => {
        rapid = callRapidHash(key, seed);
        sip = callSipHash(key, key);
      });
    });
    assert.strictEqual(rapid, callRapidHash(key, seed));
    assert.strictEqual(sip, callSipHash(key, key));
  }

  // The current size of resizable buffers is used, whatever was reported before.
  {
    const buffer = new ArrayBuffer(16, { maxByteLength: 64 });
    const tracking = new Uint8Array(buffer);
    const fixed = new Uint8Array(buffer, 0, 16);
    const offset = new Uint8Array(buffer, 8);
    tracking.set(bytes);
    for (const value of [buffer, tracking, fixed]) assertUsesContents(value);

    buffer.resize(64);
    assertUsesContents(fixed);
    for (const value of [buffer, tracking]) {
      assert.strictEqual(callRapidHash(value, seed),
                         callRapidHash(Buffer.from([...bytes, ...Array(48).fill(0)]), seed));
      assert.throws(() => callSipHash('hello', value), invalidKeyLength);
    }

    // `fixed` and `offset` are now out of bounds, and thus empty.
    buffer.resize(4);
    const head = Buffer.from(bytes.slice(0, 4));
    for (const value of [buffer, tracking]) {
      assert.strictEqual(callRapidHash(value, seed), callRapidHash(head, seed));
      assert.strictEqual(callSipHash(value, key), callSipHash(head, key));
    }
    for (const value of [fixed, offset]) {
      Object.defineProperty(value, 'byteLength', { __proto__: null, value: 16 });
      assert.strictEqual(callRapidHash(value, seed), emptyRapid);
      assert.strictEqual(callSipHash(value, key), emptySip);
      assert.throws(() => callSipHash('hello', value), invalidKeyLength);
    }
  }

  // Detached buffers are empty, even if they claim otherwise.
  {
    const buffer = new ArrayBuffer(16);
    const view = new Uint8Array(buffer);
    structuredClone(buffer, { transfer: [buffer] });
    for (const value of [buffer, view]) {
      Object.defineProperty(value, 'length', { __proto__: null, value: 16 });
      Object.defineProperty(value, 'byteLength', { __proto__: null, value: 16 });
      Object.defineProperty(value, 'detached', { __proto__: null, value: false });
      assert.strictEqual(callRapidHash(value, seed), emptyRapid);
      assert.strictEqual(callSipHash(value, key), emptySip);
      assert.throws(() => callSipHash('hello', value), invalidKeyLength);
    }
  }
}

// Run the tests with regular calls, and again with optimized callers.
runTests(callSipHash13);
runTests(callSipHash24);
eval('%PrepareFunctionForOptimization(callRapidHash)');
eval('%PrepareFunctionForOptimization(callSipHash13)');
eval('%PrepareFunctionForOptimization(callSipHash24)');
callRapidHash(Buffer.from(bytes), seed);
callSipHash13(Buffer.from(bytes), key);
callSipHash24(Buffer.from(bytes), key);
eval('%OptimizeFunctionOnNextCall(callRapidHash)');
eval('%OptimizeFunctionOnNextCall(callSipHash13)');
eval('%OptimizeFunctionOnNextCall(callSipHash24)');
runTests(callSipHash13);
runTests(callSipHash24);

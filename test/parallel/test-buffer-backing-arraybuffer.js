// Flags: --expose-internals
'use strict';
const common = require('../common');
const assert = require('assert');
const { internalBinding } = require('internal/test/binding');
const { arrayBufferViewHasBuffer } = internalBinding('util');

const tests = [
  { length: 0, expectOnHeap: true },
  { length: 48, expectOnHeap: true },
  { length: 96, expectOnHeap: false },
  { length: 1024, expectOnHeap: false },
];

for (const { length, expectOnHeap } of tests) {
  const arrays = [
    new Uint8Array(length),
    new Uint16Array(length / 2),
    new Uint32Array(length / 4),
    new Float32Array(length / 4),
    new Float64Array(length / 8),
    Buffer.alloc(length),
    Buffer.allocUnsafeSlow(length),
    // Buffer.allocUnsafe() is missing because it may use pooled allocations.
  ];

  for (const array of arrays) {
    const isOnHeap = !arrayBufferViewHasBuffer(array);
    assert.strictEqual(isOnHeap, expectOnHeap,
                       `mismatch: ${isOnHeap} vs ${expectOnHeap} ` +
                       `for ${array.constructor.name}, length = ${length}`);

    // Consistency check: Accessing .buffer should create it.
    array.buffer; // eslint-disable-line no-unused-expressions
    assert(arrayBufferViewHasBuffer(array));
  }
}

{
  const other = Buffer.alloc(16, 65);
  const fresh = () => new Uint8Array(16).fill(65);

  const a = fresh();
  assert.strictEqual(Buffer.compare(a, other), 0);
  assert.strictEqual(arrayBufferViewHasBuffer(a), false);

  const b = fresh();
  assert.strictEqual(Buffer.prototype.toString.call(b), 'A'.repeat(16));
  assert.strictEqual(arrayBufferViewHasBuffer(b), false);

  const c = fresh();
  assert.strictEqual(new TextDecoder().decode(c), 'A'.repeat(16));
  assert.strictEqual(arrayBufferViewHasBuffer(c), false);

  // eslint-disable-next-line node-core/crypto-check
  if (common.hasCrypto) {
    const crypto = require('crypto');
    const d = fresh();
    assert.strictEqual(crypto.timingSafeEqual(d, other), true);
    assert.strictEqual(arrayBufferViewHasBuffer(d), false);
  }
}

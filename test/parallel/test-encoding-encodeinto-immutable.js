// Flags: --js-immutable-arraybuffer
'use strict';

const common = require('../common');
const assert = require('assert');

if (typeof ArrayBuffer.prototype.transferToImmutable !== 'function')
  common.skip('ArrayBuffer.prototype.transferToImmutable is not available');

const encoder = new TextEncoder();
const bytes = [1, 2, 3, 4, 5, 6, 7, 8];
const immutableError = {
  code: 'ERR_INVALID_ARG_VALUE',
  name: 'TypeError',
  message: "The 'dest' argument must not be backed by an immutable " +
           'ArrayBuffer',
};

function immutable() {
  return Uint8Array.from(bytes).buffer.transferToImmutable();
}

// Encoding into an immutable destination throws and leaves the bytes
// unchanged, for both one-byte and two-byte sources.
for (const create of [
  (ab) => new Uint8Array(ab),
  (ab) => new Uint8Array(ab, 2, 4),
  (ab) => Buffer.from(ab),
  (ab) => Buffer.from(ab, 2, 4),
]) {
  for (const source of ['ab', 'éé', 'aé']) {
    const ab = immutable();
    const dest = create(ab);
    assert.throws(() => encoder.encodeInto(source, dest), immutableError);
    assert.strictEqual(ab.immutable, true);
    assert.deepStrictEqual([...new Uint8Array(ab)], bytes);
  }
}

// A zero-length source writes nothing and remains a no-op.
{
  const ab = immutable();
  const dest = new Uint8Array(ab);
  assert.deepStrictEqual(encoder.encodeInto('', dest),
                         { read: 0, written: 0 });
  assert.deepStrictEqual([...new Uint8Array(ab)], bytes);
}

// An empty immutable destination has nothing to write into.
{
  const ab = new ArrayBuffer(0).transferToImmutable();
  assert.deepStrictEqual(encoder.encodeInto('ab', new Uint8Array(ab)),
                         { read: 0, written: 0 });
}

// Invalid arguments are reported before the immutable backing store.
{
  const dest = new Uint8Array(immutable());
  assert.throws(() => encoder.encodeInto(1, dest),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => encoder.encodeInto('ab', 'dest'),
                { code: 'ERR_INVALID_ARG_TYPE' });
}

// Inspect the real backing store, regardless of shadowed public properties.
{
  const ab = immutable();
  const dest = new Uint8Array(ab);
  Object.defineProperty(ab, 'immutable', { value: false });
  Object.defineProperties(dest, {
    buffer: { value: new ArrayBuffer(ab.byteLength) },
    immutable: { value: false },
  });
  assert.throws(() => encoder.encodeInto('ab', dest), immutableError);
  assert.deepStrictEqual([...new Uint8Array(ab)], bytes);
}

// Mutable destinations are unaffected.
{
  const dest = new Uint8Array(8);
  assert.deepStrictEqual(encoder.encodeInto('ab', dest),
                         { read: 2, written: 2 });
  assert.deepStrictEqual([...dest], [0x61, 0x62, 0, 0, 0, 0, 0, 0]);
}

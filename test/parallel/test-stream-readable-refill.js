'use strict';
const common = require('../common');
const assert = require('assert');
const { Readable } = require('stream');

{
  const stream = new Readable({ highWaterMark: 4, read() {} });
  const first = Buffer.from('abcd');
  assert.strictEqual(stream.push(first), false);
  assert.strictEqual(stream.read(), first);
  assert.strictEqual(stream.readableLength, 0);

  // Refill, split a chunk, then consume the remainder and refill again.
  stream.push(Buffer.from('efgh'));
  assert.strictEqual(stream.read(2).toString(), 'ef');
  assert.strictEqual(stream.read().toString(), 'gh');
  stream.push(first);
  assert.strictEqual(stream.read(4), first);

  // unshift() normalizes a Uint8Array to a view over the same bytes.
  const view = first.subarray(1);
  stream.unshift(view);
  const result = stream.read(3);
  assert.deepStrictEqual(result, view);
  assert.strictEqual(result.buffer, view.buffer);
  assert.strictEqual(result.byteOffset, view.byteOffset);
}

{
  const stream = new Readable({ objectMode: true, read() {} });
  for (const value of [undefined, false, 0, {}, '']) {
    stream.push(value);
    assert.strictEqual(stream.read(), value);
    assert.strictEqual(stream.readableLength, 0);
  }
}

{
  const stream = new Readable({ read() {} });
  stream.setEncoding('utf8');
  stream.unshift(Buffer.from('abc'));
  assert.strictEqual(stream.read(), 'abc');
  stream.unshift(Buffer.from('xyz'));
  assert.strictEqual(stream.read(3), 'xyz');
}

{
  // A listener can be installed between notifications for successive fills.
  const stream = new Readable({ read() {} });
  stream.read(0);
  stream.push('a');
  assert.strictEqual(stream.read().toString(), 'a');
  process.nextTick(common.mustCall(() => {
    stream.prependOnceListener('readable', common.mustCall(() => {
      assert.strictEqual(stream.read().toString(), 'b');
    }));
  }));
  stream.push('b');
}

{
  const stream = new Readable({ read() {} });
  const chunk = Buffer.from('abc');
  stream.push(chunk);
  const pop = Array.prototype.pop;
  let result;
  try {
    Array.prototype.pop = common.mustNotCall();
    result = stream.read();
  } finally {
    Array.prototype.pop = pop;
  }
  assert.strictEqual(result, chunk);
}

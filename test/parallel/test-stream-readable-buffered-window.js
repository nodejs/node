'use strict';
const common = require('../common');
const assert = require('assert');
const { Readable } = require('stream');

{
  // Keep the queue full across multiple compactions, then drain it at EOF.
  const depth = 8192;
  const stream = new Readable({ objectMode: true, highWaterMark: depth, read() {} });
  for (let i = 0; i < depth; i++)
    assert.strictEqual(stream.push(i), i + 1 < depth);

  for (let i = 0; i < depth * 2; i++) {
    assert.strictEqual(stream.read(), i);
    assert.strictEqual(stream.push(i + depth), false);
  }
  assert.strictEqual(stream.readableLength, depth);
  stream.push(null);
  for (let i = depth * 2; i < depth * 3; i++)
    assert.strictEqual(stream.read(), i);
  assert.strictEqual(stream.read(), null);
  stream.on('end', common.mustCall());
}

{
  // A partial read leaves a split chunk behind a long consumed prefix.
  // Prepending and decoding must see only the unread bytes, in order.
  const stream = new Readable({ read() {} });
  const chunk = Buffer.from('ab');
  for (let i = 0; i < 8192; i++)
    stream.push(chunk);
  assert.strictEqual(stream.read(3001).toString(), 'ab'.repeat(1500) + 'a');
  stream.unshift(Buffer.from('x'));
  stream.setEncoding('utf8');
  stream.push(null);
  assert.strictEqual(stream.read(), 'xb' + 'ab'.repeat(6691));
  assert.strictEqual(stream.readableLength, 0);
}

{
  // Cross a decoded chunk boundary, first stopping inside a chunk and
  // then exactly at the end of the next one. Sizes count UTF-16 units.
  const stream = new Readable({ encoding: 'utf8', read() {} });
  for (const chunk of ['a', '😀b', 'cd', 'e', 'f'])
    stream.push(Buffer.from(chunk));
  stream.push(null);
  assert.strictEqual(stream.read(3), 'a😀');
  assert.strictEqual(stream.read(3), 'bcd');
  assert.strictEqual(stream.read(), 'ef');
}

{
  const stream = new Readable({ read() {} });
  const chunks = ['ab', 'cd', 'ef', 'gh'].map((s) => Buffer.from(s));
  for (const chunk of chunks)
    stream.push(chunk);
  assert.strictEqual(stream.read(2), chunks[0]);
  assert.strictEqual(stream.read(4).toString(), 'cdef');
  assert.strictEqual(stream.read(2), chunks[3]);
  stream.push(Buffer.from('ij'));
  stream.push(Buffer.from('kl'));
  assert.strictEqual(stream.read(4).toString(), 'ijkl');
}

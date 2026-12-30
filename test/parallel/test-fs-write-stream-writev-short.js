'use strict';
const common = require('../common');
const assert = require('assert');
const fs = require('fs');

{
  const first = Buffer.from('abcd');
  const middle = Buffer.from('012345').subarray(1, 5);
  const last = Buffer.from('efgh');
  const writes = [2, 4, 'EAGAIN', 0, 2, 4];
  const expected = ['abcd1234efgh', 'cd1234efgh', '34efgh', '34efgh', '34efgh', 'efgh'];
  let attempt = 0;

  const stream = fs.createWriteStream(null, {
    fd: 42,
    fs: {
      writev: common.mustCall((fd, chunks, position, callback) => {
        assert.strictEqual(position, undefined);
        assert.strictEqual(Buffer.concat(chunks).toString(), expected[attempt]);
        assert.strictEqual(chunks.at(-1), last);
        if (attempt === 2) {
          assert.strictEqual(chunks[0].buffer, middle.buffer);
          assert.strictEqual(chunks[0].byteOffset, middle.byteOffset + 2);
        }
        const result = writes[attempt++];
        if (result === 'EAGAIN') {
          process.nextTick(callback, Object.assign(new Error(), { code: result }));
        } else {
          process.nextTick(callback, null, result, chunks);
        }
      }, writes.length),
      close: common.mustCall((fd, callback) => process.nextTick(callback)),
    },
  });

  stream.on('error', common.mustNotCall());
  stream.on('close', common.mustCall(() => {
    assert.strictEqual(stream.bytesWritten, 12);
  }));
  stream.cork();
  stream.write(first);
  stream.write(Buffer.alloc(0));
  stream.write(middle);
  stream.end(last);
}

{
  const count = 4097;
  let written = 0;
  const writer = fs.createWriteStream(null, {
    fd: 42,
    start: 11,
    fs: {
      writev: common.mustCallAtLeast((fd, chunks, position, callback) => {
        assert.strictEqual(position, 11 + written);
        if (written > 0) assert(chunks.length <= 1024);
        const length = written === 0 ? 1 : chunks.length;
        for (let i = 0; i < length; i++) {
          assert.strictEqual(chunks[i][0], (written + i) % 251);
        }
        written += length;
        process.nextTick(callback, null, length, chunks);
      }, 2),
      close: common.mustCall((fd, callback) => process.nextTick(callback)),
    },
  });
  writer.on('close', common.mustCall(() => {
    assert.strictEqual(written, count);
    assert.strictEqual(writer.bytesWritten, count);
  }));
  writer.cork();
  for (let i = 0; i < count; i++) writer.write(Buffer.from([i % 251]));
  writer.end();
}

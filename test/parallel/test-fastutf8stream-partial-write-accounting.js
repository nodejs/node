'use strict';

const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('node:assert');
const fs = require('node:fs');

tmpdir.refresh();
let fileCounter = 0;

// Expected UTF-16 lengths after each single-byte completion. A partially
// written character retains its entire length until its last byte is written.
const cases = [
  { data: 'abz', remaining: [2, 1, 0] },
  { data: 'aéz', remaining: [2, 2, 1, 0] },
  { data: 'a中z', remaining: [2, 2, 2, 1, 0] },
  { data: 'a🌍z', remaining: [3, 3, 3, 3, 1, 0] },
];

for (const { data, remaining } of cases) {
  const dest = tmpdir.resolve(`admission-${fileCounter++}.log`);
  const limit = 16387; // Default high-water mark.
  let queued = limit - data.length;
  let writes = 0;
  let completions = 0;
  let sawString = false;
  let sawBuffer = false;
  const stream = new fs.Utf8Stream({
    fd: fs.openSync(dest, 'w'),
    maxLength: limit,
    fs: {
      write: common.mustCallAtLeast((fd, chunk, ...args) => {
        // Both overloads must remain usable by a conforming fs adapter.
        if (typeof chunk === 'string') {
          sawString = true;
          assert.strictEqual(args.length, 2);
          assert.strictEqual(args[0], 'utf8');
        } else {
          sawBuffer = true;
          assert.ok(Buffer.isBuffer(chunk));
          assert.strictEqual(args.length, 1);
        }
        const cb = args.at(-1);
        assert.strictEqual(typeof cb, 'function');
        const buf = Buffer.from(chunk);
        const length = writes++ < remaining.length ? 1 : buf.length;
        fs.write(fd, buf, 0, length, null, cb);
      }),
    },
  });
  stream.on('error', common.mustNotCall());
  stream.on('drop', common.mustCall((chunk) => {
    assert.strictEqual(chunk, '!');
  }, remaining.length));
  stream.on('write', common.mustCallAtLeast((n) => {
    if (completions === remaining.length) return;
    assert.strictEqual(n, 1);
    const pending = queued + remaining[completions++];
    assert.strictEqual(stream.write(''), pending < limit);
    const released = limit - pending;
    if (released > 0) {
      assert.strictEqual(stream.write('x'.repeat(released)), false);
      queued += released;
    }
    // Admission at the limit succeeded; exceeding it drops only this input.
    assert.strictEqual(stream.write('!'), false);
    assert.strictEqual(stream.contentMode, 'utf8');
    if (completions === remaining.length) stream.end();
  }, remaining.length + 1));
  stream.on('finish', common.mustCall());
  stream.on('close', common.mustCall(() => {
    assert.ok(sawString);
    assert.strictEqual(sawBuffer, data !== 'abz');
    assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from(data + 'x'.repeat(limit)));
  }));
  assert.strictEqual(stream.write(data), true);
  assert.strictEqual(stream.write('x'.repeat(queued)), false);
}

// Retry callbacks expose string lengths, even when the next filesystem call
// needs a byte suffix. Verify these values in async, sync, and flushSync paths.
for (const { data, remaining } of cases) {
  for (const mode of ['async', 'sync', 'flushSync']) {
    const dest = tmpdir.resolve(`retry-length-${fileCounter++}.log`);
    let writes = 0;
    const prepareWrite = (chunk) => {
      if (++writes === 2) {
        throw Object.assign(new Error('EAGAIN'), { code: 'EAGAIN' });
      }
      const buf = Buffer.from(chunk);
      return writes === 1 ? buf.subarray(0, 2) : buf;
    };
    const stream = new fs.Utf8Stream({
      fd: fs.openSync(dest, 'w'),
      sync: mode === 'sync',
      retryEAGAIN: common.mustCall((err, writingLength, queuedLength) => {
        assert.strictEqual(err.code, 'EAGAIN');
        assert.strictEqual(writingLength, remaining[1]);
        assert.strictEqual(queuedLength, 4);
        assert.strictEqual(stream.contentMode, 'utf8');
        return true;
      }),
      fs: {
        write(fd, chunk, ...args) {
          const cb = args.at(-1);
          let buf;
          try {
            buf = prepareWrite(chunk);
          } catch (err) {
            process.nextTick(cb, err);
            return;
          }
          fs.write(fd, buf, cb);
        },
        writeSync(fd, chunk) {
          return fs.writeSync(fd, prepareWrite(chunk));
        },
      },
    });
    stream.on('error', common.mustNotCall());
    stream.once('write', common.mustCall((n) => {
      assert.strictEqual(n, 2);
      stream.write('q🌍中');
      if (mode === 'flushSync') stream.flushSync();
    }));
    stream.on('finish', common.mustCall());
    stream.on('close', common.mustCall(() => {
      assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from(data + 'q🌍中'));
    }));
    stream.write(data);
    stream.end();
  }
}

// A queued string below minLength stays buffered after a partial write drains;
// a string above it must continue automatically. Byte length must not decide.
for (const queued of ['🌍', '中🌍x']) {
  const dest = tmpdir.resolve(`minimum-${fileCounter++}.log`);
  const initial = 'abc🌍';
  const stream = new fs.Utf8Stream({
    fd: fs.openSync(dest, 'w'),
    minLength: 3,
    fs: {
      write(fd, chunk, ...args) {
        fs.write(fd, Buffer.from(chunk).subarray(0, 1), args.at(-1));
      },
    },
  });
  stream.on('error', common.mustNotCall());
  stream.once('drain', common.mustCall(() => {
    const expected = queued === '🌍' ? initial : initial + queued;
    assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from(expected));
    stream.flush(common.mustSucceed(() => stream.end()));
  }));
  stream.on('finish', common.mustCall());
  stream.on('close', common.mustCall(() => {
    assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from(initial + queued));
  }));
  stream.write(initial);
  stream.write(queued);
}

'use strict';

// A short write can commit part of a UTF-8 character. Retrying must write
// only the remaining bytes, including when the cut is inside a character.
const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('node:assert');
const fs = require('node:fs');

tmpdir.refresh();
let fileCounter = 0;

// Commit every reported byte to a real file; reporting a short write without
// writing its prefix would hide duplicate bytes on subsequent writes.
function testWrite(data, steps, sync, flushSync = false) {
  const dest = tmpdir.resolve(`partial-${fileCounter++}.log`);
  steps = steps.slice();
  const retryCount = steps.filter((step) => typeof step === 'string').length;
  const nextWrite = common.mustCallAtLeast((data) => {
    assert.strictEqual(stream.contentMode, 'utf8');
    const step = steps.shift();
    if (typeof step === 'string') {
      throw Object.assign(new Error(step), { code: step });
    }
    const buf = Buffer.from(data);
    return buf.subarray(0, step ?? buf.length);
  });
  const stream = new fs.Utf8Stream({
    fd: fs.openSync(dest, 'w'),
    sync,
    minLength: flushSync ? 1000 : 0,
    retryEAGAIN: retryCount ? common.mustCall(() => true, retryCount) : common.mustNotCall(),
    fs: {
      write(fd, data, ...args) {
        const cb = args.at(-1);
        let buf;
        try {
          buf = nextWrite(data);
        } catch (err) {
          process.nextTick(cb, err);
          return;
        }
        fs.write(fd, buf, cb);
      },
      writeSync(fd, data) {
        return fs.writeSync(fd, nextWrite(data));
      },
    },
  });
  stream.on('error', common.mustNotCall());
  stream.on('finish', common.mustCall());
  stream.on('close', common.mustCall(() => {
    assert.strictEqual(stream.contentMode, 'utf8');
    assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from(data));
  }));
  stream.write(data);
  if (flushSync) stream.flushSync();
  stream.end();
}

for (const sync of [false, true]) {
  for (const data of ['abc中def', 'hello🌍world', 'café!', '中', '🌍', 'ascii', '\ud800x\udc00']) {
    // Include zero, character boundaries, every split within a character,
    // and a full write, in both normal and explicit synchronous flushes.
    for (let n = 0; n <= Buffer.byteLength(data); n++) {
      testWrite(data, [n], sync);
      testWrite(data, [n], sync, true);
    }
  }
  testWrite('é中🌍!', [1, 0, 1, 1, 1, 1, 1, 1, 1, 1], sync);
  for (const code of ['EAGAIN', 'EBUSY']) {
    testWrite('abc中def', [4, code, 0, 1], sync);
    testWrite('abc中def', [4, code, 0, 1], sync, true);
  }
}

// flushSync() can take over a split remainder from a 'write' listener or
// while a retry timer is pending. In both cases it must precede queued data.
for (const takeover of ['write', 'retry']) {
  const dest = tmpdir.resolve(`takeover-${fileCounter++}.log`);
  let calls = 0;
  const stream = new fs.Utf8Stream({
    fd: fs.openSync(dest, 'w'),
    retryEAGAIN: takeover === 'retry' ? common.mustCall(() => {
      process.nextTick(() => stream.flushSync());
      return true;
    }) : common.mustNotCall(),
    fs: {
      write: common.mustCall((fd, data, ...args) => {
        const cb = args.at(-1);
        if (++calls === 1) {
          fs.write(fd, Buffer.from(data).subarray(0, 4), cb);
        } else {
          assert.strictEqual(takeover, 'retry');
          assert.strictEqual(calls, 2);
          process.nextTick(cb, Object.assign(new Error('EAGAIN'), { code: 'EAGAIN' }));
        }
      }, takeover === 'retry' ? 2 : 1),
    },
  });
  stream.on('error', common.mustNotCall());
  stream.on('finish', common.mustCall());
  stream.on('close', common.mustCall(() => {
    assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from('abc中defé🌍'));
  }));
  if (takeover === 'write') {
    stream.once('write', common.mustCall(() => stream.flushSync()));
  }
  stream.write('abc中def');
  stream.write('é🌍');
  stream.end();
}

// Without end(), a partial multi-byte write must still drain queued chunks.
{
  const dest = tmpdir.resolve(`queued-${fileCounter++}.log`);
  const stream = new fs.Utf8Stream({
    fd: fs.openSync(dest, 'w'),
    maxWrite: 1,
    fs: {
      write(fd, data, ...args) {
        fs.write(fd, Buffer.from(data).subarray(0, 1), args.at(-1));
      },
    },
  });
  stream.on('error', common.mustNotCall());
  stream.once('drain', common.mustCall(() => {
    assert.strictEqual(stream.writing, false);
    assert.strictEqual(stream.contentMode, 'utf8');
    assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from('é中🌍'));
    stream.end();
  }));
  stream.on('finish', common.mustCall());
  stream.on('close', common.mustCall());
  stream.write('é');
  stream.write('中');
  stream.write('🌍');
}

// A failed synchronous flush must retain progress for a subsequent flush or
// asynchronous write, including when another write is already in flight.
for (const inFlight of [false, true]) {
  for (const resume of ['flushSync', 'async']) {
    const dest = tmpdir.resolve(`recovery-${fileCounter++}.log`);
    let fail = !inFlight;
    let partial = true;
    let completeWrite;
    const stream = new fs.Utf8Stream({
      fd: fs.openSync(dest, 'w'),
      retryEAGAIN: common.mustCall(() => false),
      fs: {
        write(fd, data, ...args) {
          const cb = args.at(-1);
          if (inFlight && completeWrite === undefined) {
            completeWrite = () => fs.write(fd, data, cb);
          } else if (!inFlight && partial) {
            partial = false;
            fs.write(fd, Buffer.from(data).subarray(0, 4), cb);
          } else {
            fs.write(fd, data, cb);
          }
        },
        writeSync(fd, data) {
          if (fail) {
            fail = false;
            throw Object.assign(new Error('EAGAIN'), { code: 'EAGAIN' });
          }
          if (partial) {
            partial = false;
            fail = true;
            return fs.writeSync(fd, Buffer.from(data).subarray(0, 4));
          }
          return fs.writeSync(fd, data);
        },
      },
    });
    stream.on('error', common.mustNotCall());
    stream.on('finish', common.mustCall());
    stream.on('close', common.mustCall(() => {
      const data = Buffer.from('abc中def');
      const expected = !inFlight ? data : resume === 'flushSync' ?
        Buffer.concat([data, Buffer.from('prefix')]) :
        Buffer.concat([data.subarray(0, 4), Buffer.from('prefix'), data.subarray(4)]);
      assert.deepStrictEqual(fs.readFileSync(dest), expected);
    }));
    if (inFlight) {
      stream.write('prefix');
      stream.write('abc中def');
    } else {
      stream.once('write', common.mustCall(() => {
        assert.throws(() => stream.flushSync(), { code: 'EAGAIN' });
        if (resume === 'flushSync') stream.flushSync();
      }));
      stream.write('abc中def');
    }
    if (inFlight) {
      assert.throws(() => stream.flushSync(), { code: 'EAGAIN' });
      if (resume === 'flushSync') stream.flushSync();
      completeWrite();
    }
    stream.end();
  }
}

// Appending input after an interrupted flush must not change the encoding of
// a character whose leading bytes have already been committed.
{
  const dest = tmpdir.resolve(`surrogate-${fileCounter++}.log`);
  let calls = 0;
  const stream = new fs.Utf8Stream({
    fd: fs.openSync(dest, 'w'),
    minLength: 1000,
    retryEAGAIN: common.mustCall(() => false),
    fs: {
      writeSync(fd, data) {
        if (++calls === 1) {
          return fs.writeSync(fd, Buffer.from(data).subarray(0, 1));
        }
        throw Object.assign(new Error('EAGAIN'), { code: 'EAGAIN' });
      },
    },
  });
  stream.on('error', common.mustNotCall());
  stream.on('finish', common.mustCall());
  stream.on('close', common.mustCall(() => {
    assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from('\ufffd\ufffd'));
  }));
  stream.write('\ud800');
  assert.throws(() => stream.flushSync(), { code: 'EAGAIN' });
  stream.write('\udc00');
  stream.end();
}

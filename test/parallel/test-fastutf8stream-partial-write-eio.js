'use strict';

// A non-retryable error must not discard the unwritten bytes of a split
// character or allow a flush or finish to report success before recovery.
const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('node:assert');
const fs = require('node:fs');

tmpdir.refresh();
let fileCounter = 0;

function shortWriteThenError(limit, error) {
  let calls = 0;
  const commit = common.mustCallAtLeast((fd, data) => {
    if (++calls === 2) throw error;
    const bytes = Buffer.from(data);
    return fs.writeSync(fd, calls === 1 ? bytes.subarray(0, limit) : bytes);
  }, 3);
  return {
    write(fd, data, ...args) {
      const cb = args.at(-1);
      let written;
      try {
        written = commit(fd, data);
      } catch (err) {
        process.nextTick(cb, err);
        return;
      }
      process.nextTick(cb, null, written);
    },
    writeSync: commit,
  };
}

for (const sync of [false, true]) {
  // flush() and end() recover after a normal write fails on the suffix.
  {
    const dest = tmpdir.resolve(`write-eio-${fileCounter++}.log`);
    const eio = Object.assign(new Error('EIO'), { code: 'EIO' });
    let flushed = false;
    const stream = new fs.Utf8Stream({
      fd: fs.openSync(dest, 'w'),
      sync,
      fs: shortWriteThenError(1, eio),
      retryEAGAIN: common.mustNotCall(),
    });
    stream.once('error', common.mustCall((err) => {
      assert.strictEqual(err, eio);
      assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from([0xe4]));
      stream.flush(common.mustSucceed(() => {
        assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from('中'));
        flushed = true;
      }));
      stream.end();
    }));
    stream.on('finish', common.mustCall(() => {
      assert.strictEqual(flushed, true);
    }));
    stream.on('close', common.mustCall(() => {
      assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from('中'));
    }));
    stream.on('ready', common.mustCall(() => stream.write('中')));
  }

  // A second flushSync() resumes the exact byte suffix after the first throws.
  {
    const dest = tmpdir.resolve(`flush-eio-${fileCounter++}.log`);
    const eio = Object.assign(new Error('EIO'), { code: 'EIO' });
    const stream = new fs.Utf8Stream({
      fd: fs.openSync(dest, 'w'),
      sync,
      minLength: 4096,
      fs: shortWriteThenError(4, eio),
      retryEAGAIN: common.mustNotCall(),
    });
    stream.on('error', common.mustNotCall());
    stream.on('finish', common.mustCall());
    stream.on('close', common.mustCall(() => {
      assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from('abc中def'));
    }));
    stream.on('ready', common.mustCall(() => {
      stream.write('abc中def');
      assert.throws(() => stream.flushSync(), (err) => err === eio);
      assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from([0x61, 0x62, 0x63, 0xe4]));
      stream.flushSync();
      assert.deepStrictEqual(fs.readFileSync(dest), Buffer.from('abc中def'));
      stream.end();
    }));
  }
}

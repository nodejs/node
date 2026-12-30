// Flags: --disable-warning=ExperimentalWarning
'use strict';

// Regression test for https://github.com/nodejs/node/issues/68502:
// fs.promises.open() on a mounted VFS must normalize FileHandle.read()/write()
// arguments the same way as a native FileHandle.

const common = require('../common');
const assert = require('assert');
const fs = require('fs');
const fsp = require('fs/promises');
const path = require('path');
const vfs = require('node:vfs');

(async () => {
  const myVfs = vfs.create();
  myVfs.writeFileSync('/f.txt', 'hello world');
  const mount = myVfs.mount();
  const file = path.join(mount, 'f.txt');
  try {
    {
      const fh = await fsp.open(file, 'r+');
      try {
        const r = await fh.read(Buffer.alloc(5));
        assert.strictEqual(r.bytesRead, 5);
        assert.strictEqual(r.buffer.toString('utf8'), 'hello');

        const w = await fh.write(Buffer.from('HELLO'));
        assert.strictEqual(w.bytesWritten, 5);
        assert.strictEqual(fs.readFileSync(file, 'utf8'), 'HELLO world');

        const ws = await fh.write('HELLO');
        assert.strictEqual(ws.bytesWritten, 5);
      } finally {
        await fh.close();
      }
    }
    {
      myVfs.writeFileSync('/f.txt', 'hello world');
      const fh = await fsp.open(file, 'r+');
      try {
        const r = await fh.read({ buffer: Buffer.alloc(8), offset: 1, length: 5 });
        assert.strictEqual(r.bytesRead, 5);
        assert.strictEqual(r.buffer.toString('utf8', 1, 6), 'hello');

        const r2 = await fh.read(Buffer.alloc(8), { offset: 2, length: 3, position: 6 });
        assert.strictEqual(r2.bytesRead, 3);
        assert.strictEqual(r2.buffer.toString('utf8', 2, 5), 'wor');

        const w = await fh.write(Buffer.from('xxHELLOyy'), { offset: 2, length: 5, position: 0 });
        assert.strictEqual(w.bytesWritten, 5);
        assert.strictEqual(fs.readFileSync(file, 'utf8'), 'HELLO world');

        const wp = await fh.write('HELLO', 6);
        assert.strictEqual(wp.bytesWritten, 5);
        assert.strictEqual(fs.readFileSync(file, 'utf8'), 'HELLO HELLO');
      } finally {
        await fh.close();
      }
    }
  } finally {
    myVfs.unmount();
  }
})().then(common.mustCall());

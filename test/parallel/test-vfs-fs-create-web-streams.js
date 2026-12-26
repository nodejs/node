// Flags: --disable-warning=ExperimentalWarning
'use strict';

// fs.createWebReadable() and fs.createWebWritable() work while a VFS is
// mounted, both for files inside the mount point and for real files.

require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const { test } = require('node:test');
const vfs = require('node:vfs');

tmpdir.refresh();

async function collect(stream) {
  const chunks = [];
  for await (const chunk of stream) chunks.push(chunk);
  return Buffer.concat(chunks).toString();
}

async function writeAll(writable, chunks) {
  const writer = writable.getWriter();
  for (const chunk of chunks) await writer.write(chunk);
  await writer.close();
}

test('web streams on VFS and real files while a VFS is mounted', async () => {
  const myVfs = vfs.create();
  myVfs.mkdirSync('/src', { recursive: true });
  myVfs.writeFileSync('/src/hello.txt', 'hello world');
  const mountPoint = myVfs.mount();
  try {
    // Reading a file inside the mount point.
    const inVfs = path.join(mountPoint, 'src/hello.txt');
    assert.strictEqual(await collect(fs.createWebReadable(inVfs)), 'hello world');
    assert.strictEqual(
      await collect(fs.createWebReadable(inVfs, { start: 6, end: 10 })),
      'world');

    // Writing a file inside the mount point.
    const outVfs = path.join(mountPoint, 'src/out.txt');
    await writeAll(fs.createWebWritable(outVfs), ['web ', 'stream']);
    assert.strictEqual(fs.readFileSync(outVfs, 'utf8'), 'web stream');

    // Real files are unaffected by the mounted VFS.
    const real = tmpdir.resolve('vfs-real.txt');
    await writeAll(fs.createWebWritable(real), ['real ', 'file']);
    assert.strictEqual(fs.readFileSync(real, 'utf8'), 'real file');
    assert.strictEqual(await collect(fs.createWebReadable(real)), 'real file');
  } finally {
    myVfs.unmount();
  }
});

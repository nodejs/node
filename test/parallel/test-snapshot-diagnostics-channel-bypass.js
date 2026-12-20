'use strict';

require('../common');
const fs = require('fs');
const tmpdir = require('../common/tmpdir');
const { spawnSyncAndAssert, spawnSyncAndExitWithoutError } = require('../common/child_process');

tmpdir.refresh();

// Test 1: native channel with only a bypassId subscriber keeps active count after snapshot restore.
{
  const blobPath = tmpdir.resolve('sub-snapshot.blob');
  const entryPath = tmpdir.resolve('sub-entry.js');
  const targetFile = tmpdir.resolve('data.txt');
  fs.writeFileSync(targetFile, 'hello', 'utf8');

  fs.writeFileSync(entryPath, `
'use strict';
const assert = require('assert');
const dc = require('node:diagnostics_channel');
const fs = require('node:fs');
const v8 = require('v8');

const key = Symbol('snapshot-bypass-sub');
const ch = dc.channel('uv.threadpool.work.fs.readfile');
let count = 0;
ch.subscribe(() => { count++; }, { bypassId: key });

v8.startupSnapshot.setDeserializeMainFunction(() => {
  fs.readFile(${JSON.stringify(targetFile)}, (err) => {
    assert.ifError(err);
    assert.ok(count > 0);
    const beforeBypass = count;
    dc.bypass(key, () => {
      fs.readFile(${JSON.stringify(targetFile)}, (err2) => {
        assert.ifError(err2);
        assert.strictEqual(count, beforeBypass);
        console.log('sub-ok');
      });
    });
  });
});
`, 'utf8');

  spawnSyncAndExitWithoutError(process.execPath, [
    '--snapshot-blob',
    blobPath,
    '--build-snapshot',
    entryPath,
  ], {
    cwd: tmpdir.path,
  });

  spawnSyncAndAssert(process.execPath, [
    '--snapshot-blob',
    blobPath,
  ], {
    cwd: tmpdir.path,
  }, {
    stdout: 'sub-ok',
    stderr: '',
    trim: true,
  });
}

// Test 2: native channel with only a bypassId store keeps active count after snapshot restore.
{
  const blobPath = tmpdir.resolve('store-snapshot.blob');
  const entryPath = tmpdir.resolve('store-entry.js');
  const targetFile = tmpdir.resolve('store-data.txt');
  fs.writeFileSync(targetFile, 'world', 'utf8');

  fs.writeFileSync(entryPath, `
'use strict';
const assert = require('assert');
const { AsyncLocalStorage } = require('node:async_hooks');
const dc = require('node:diagnostics_channel');
const fs = require('node:fs');
const v8 = require('v8');

const key = { id: 'snapshot-bypass-store' };
const ch = dc.channel('uv.threadpool.work.fs.readfile');
const store = new AsyncLocalStorage();
let transforms = 0;
ch.bindStore(store, (data) => {
  transforms++;
  return data;
}, { bypassId: key });

v8.startupSnapshot.setDeserializeMainFunction(() => {
  fs.readFile(${JSON.stringify(targetFile)}, (err) => {
    assert.ifError(err);
    assert.ok(transforms > 0);
    const beforeBypass = transforms;
    dc.bypass(key, () => {
      fs.readFile(${JSON.stringify(targetFile)}, (err2) => {
        assert.ifError(err2);
        assert.strictEqual(transforms, beforeBypass);
        console.log('store-ok');
      });
    });
  });
});
`, 'utf8');

  spawnSyncAndExitWithoutError(process.execPath, [
    '--snapshot-blob',
    blobPath,
    '--build-snapshot',
    entryPath,
  ], {
    cwd: tmpdir.path,
  });

  spawnSyncAndAssert(process.execPath, [
    '--snapshot-blob',
    blobPath,
  ], {
    cwd: tmpdir.path,
  }, {
    stdout: 'store-ok',
    stderr: '',
    trim: true,
  });
}

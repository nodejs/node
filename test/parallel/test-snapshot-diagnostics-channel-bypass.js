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
      ch.publish({});
    });
    assert.strictEqual(count, beforeBypass);
    console.log('sub-ok');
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

  fs.writeFileSync(entryPath, `
'use strict';
const assert = require('assert');
const { AsyncLocalStorage } = require('node:async_hooks');
const dc = require('node:diagnostics_channel');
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
  const { internalBinding } = require('internal/test/binding');
  const dc_binding = internalBinding('diagnostics_channel');
  assert.notStrictEqual(ch._index, undefined);
  assert.strictEqual(dc_binding.subscribers[ch._index], 1);
  ch.runStores({}, () => {});
  assert.strictEqual(transforms, 1);
  dc.bypass(key, () => {
    ch.runStores({}, () => {});
  });
  assert.strictEqual(transforms, 1);
  assert.strictEqual(ch.unbindStore(store), true);
  assert.strictEqual(dc_binding.subscribers[ch._index], 0);
  console.log('store-ok');
});
`, 'utf8');

  // Suppress async_hooks snapshot warning during build so --disable-warning is not frozen empty.
  spawnSyncAndExitWithoutError(process.execPath, [
    '--no-warnings',
    '--expose-internals',
    '--snapshot-blob',
    blobPath,
    '--build-snapshot',
    entryPath,
  ], {
    cwd: tmpdir.path,
  });

  spawnSyncAndAssert(process.execPath, [
    '--disable-warning=internal/test/binding',
    '--expose-internals',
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

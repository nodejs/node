'use strict';

// This tests that the tls_wrap binding can be included in a snapshot, which
// requires all of its callbacks to be registered as external references.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const {
  spawnSyncAndAssert,
  spawnSyncAndExitWithoutError,
} = require('../common/child_process');
const tmpdir = require('../common/tmpdir');
const fixtures = require('../common/fixtures');

tmpdir.refresh();
const blobPath = tmpdir.resolve('snapshot.blob');

spawnSyncAndExitWithoutError(process.execPath, [
  '--expose-internals',
  '--snapshot-blob',
  blobPath,
  '--build-snapshot',
  fixtures.path('snapshot', 'tls-wrap-binding.js'),
], {
  cwd: tmpdir.path,
});

spawnSyncAndAssert(process.execPath, [
  '--expose-internals',
  '--snapshot-blob',
  blobPath,
], {
  cwd: tmpdir.path,
}, {
  stdout: 'deserialized tls_wrap',
  trim: true,
});

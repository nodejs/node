// Flags: --permission --allow-fs-read=* --allow-fs-write=* --allow-child-process --allow-env=NODE_TEST_DIR,TEST_*
'use strict';

const common = require('../common');
const { isMainThread } = require('worker_threads');

if (!isMainThread) {
  common.skip('This test only works on a main thread');
}

const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const { pathToFileURL } = require('node:url');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

const parentDir = tmpdir.resolve('pkg-scope-parent');
const allowedDir = path.join(parentDir, 'allowed');
fs.mkdirSync(allowedDir, { recursive: true });

fs.writeFileSync(
  path.join(parentDir, 'package.json'),
  JSON.stringify({
    type: 'module',
    imports: { '#secret': './secret.js' },
  }),
);
fs.writeFileSync(path.join(allowedDir, 'cjs.js'), 'module.exports = "cjs";\n');

const deniedEntry = path.join(allowedDir, 'denied.mjs');
fs.writeFileSync(deniedEntry, `
import assert from 'node:assert';
import cjs from './cjs.js';

assert.strictEqual(cjs, 'cjs');
assert.throws(
  () => import.meta.resolve('#secret'),
  { code: 'ERR_PACKAGE_IMPORT_NOT_DEFINED' },
);
`);

const allowedEntry = path.join(allowedDir, 'allowed.mjs');
fs.writeFileSync(allowedEntry, `
import assert from 'node:assert';

assert.strictEqual(
  import.meta.resolve('#secret'),
  ${JSON.stringify(pathToFileURL(path.join(parentDir, 'secret.js')).href)},
);
`);

{
  const { status, stderr } = spawnSync(
    process.execPath,
    ['--permission', '--allow-fs-read', allowedDir, deniedEntry],
  );
  assert.strictEqual(status, 0, stderr.toString());
}

{
  const { status, stderr } = spawnSync(
    process.execPath,
    ['--permission', '--allow-fs-read', parentDir, allowedEntry],
  );
  assert.strictEqual(status, 0, stderr.toString());
}

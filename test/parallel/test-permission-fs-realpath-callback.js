'use strict';

// Callback fs.realpath used to walk with the public, permission-checked
// fs.lstat. A symlink inside the grant that points outside it was denied,
// and a missing path inside the grant came back as ERR_ACCESS_DENIED.
// realpathSync and fs.promises.realpath already allow the first and report
// ENOENT for the second.

require('../common');
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const { spawnSyncAndExitWithoutError } = require('../common/child_process');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const allowed = tmpdir.resolve('allowed');
const denied = tmpdir.resolve('denied');
fs.mkdirSync(allowed);
fs.mkdirSync(denied);
const target = path.join(denied, 'target.txt');
fs.writeFileSync(target, 't');
const link = path.join(allowed, 'link');
fs.symlinkSync(target, link);

const script = `
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const allowed = ${JSON.stringify(allowed)};
const denied = ${JSON.stringify(denied)};
const link = path.join(allowed, 'link');
const missing = path.join(allowed, 'missing');
const outside = path.join(denied, 'nope');
const target = path.join(denied, 'target.txt');

function callbackResult(fn, file) {
  return new Promise((resolve, reject) => {
    fn(file, (err, result) => (err ? reject(err) : resolve(result)));
  });
}

(async () => {
  assert.strictEqual(fs.realpathSync(link), target);
  assert.strictEqual(await callbackResult(fs.realpath, link), target);
  await assert.rejects(callbackResult(fs.realpath, missing), { code: 'ENOENT' });
  await assert.rejects(callbackResult(fs.realpath, outside), {
    code: 'ERR_ACCESS_DENIED',
    permission: 'FileSystemRead',
  });
  assert.strictEqual(await fs.promises.realpath(link), target);
})();
`;

spawnSyncAndExitWithoutError(process.execPath, [
  '--permission',
  `--allow-fs-read=${allowed}`,
  '-e',
  script,
]);

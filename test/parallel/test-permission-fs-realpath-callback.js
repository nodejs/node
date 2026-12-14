'use strict';

// Callback fs.realpath walked with the public, permission-checked fs.lstat.
// The first ancestor outside the grant was denied, so a file fully inside
// the grant came back as ERR_ACCESS_DENIED, and a missing path inside the
// grant did too. realpathSync checks the input path once and then walks
// with the binding.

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
fs.writeFileSync(path.join(allowed, 'file.txt'), 't');

const script = `
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const allowed = ${JSON.stringify(allowed)};
const denied = ${JSON.stringify(denied)};
const file = path.join(allowed, 'file.txt');
const missing = path.join(allowed, 'missing');
const outside = path.join(denied, 'nope');

function callbackResult(fn, target) {
  return new Promise((resolve, reject) => {
    fn(target, (err, result) => (err ? reject(err) : resolve(result)));
  });
}

(async () => {
  const expected = fs.realpathSync(file);
  assert.strictEqual(await callbackResult(fs.realpath, file), expected);
  assert.strictEqual(await fs.promises.realpath(file), expected);
  await assert.rejects(callbackResult(fs.realpath, missing), { code: 'ENOENT' });
  await assert.rejects(callbackResult(fs.realpath, outside), {
    code: 'ERR_ACCESS_DENIED',
    permission: 'FileSystemRead',
  });
})();
`;

spawnSyncAndExitWithoutError(process.execPath, [
  '--permission',
  `--allow-fs-read=${allowed}`,
  '-e',
  script,
]);

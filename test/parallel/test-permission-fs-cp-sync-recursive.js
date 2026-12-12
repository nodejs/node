'use strict';

require('../common');
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const { spawnSyncAndExitWithoutError } = require('../common/child_process');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

const source = tmpdir.resolve('source');
fs.mkdirSync(source);
fs.writeFileSync(path.join(source, 'file'), 'content');

function run(src, dest, read, write, script, late = false) {
  spawnSyncAndExitWithoutError(process.execPath, [
    '--permission',
    `--allow-fs-read=${read}`,
    `--allow-fs-read=${dest}/*`,
    ...write.split(',').map((grant) => `--allow-fs-write=${grant}`),
    '-e', script,
    JSON.stringify([src, dest]),
    String(late),
  ]);
}

const copy = `
  const assert = require('node:assert');
  const fs = require('node:fs');
  const path = require('node:path');
  const [src, dest] = JSON.parse(process.argv[1]);
  if (process.argv[2] === 'true') {
    fs.mkdirSync(src);
    fs.writeFileSync(path.join(src, 'file'), 'content');
  }
  assert.throws(() => fs.cpSync(src, dest, { recursive: true }), {
    code: 'ERR_ACCESS_DENIED',
  });
`;

const exactDest = tmpdir.resolve('exact-dest');
run(source, exactDest, `${source}/*`, exactDest, copy);
assert.strictEqual(fs.existsSync(path.join(exactDest, 'file')), false);

const lateSource = tmpdir.resolve('late-source');
const lateDest = tmpdir.resolve('late-dest');
run(lateSource, lateDest, lateSource, `${lateSource}/*,${lateDest}/*`, copy, true);
assert.strictEqual(fs.existsSync(path.join(lateDest, 'file')), false);

const allowedDest = tmpdir.resolve('allowed-dest');
run(source, allowedDest, `${source}/*`, `${allowedDest}/*`, `
  const assert = require('node:assert');
  const fs = require('node:fs');
  const path = require('node:path');
  const [src, dest] = JSON.parse(process.argv[1]);
  fs.cpSync(src, dest, { recursive: true });
  assert.strictEqual(fs.readFileSync(path.join(dest, 'file'), 'utf8'), 'content');
`);

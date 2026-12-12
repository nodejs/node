'use strict';

require('../common');
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const { spawnSyncAndExitWithoutError } = require('../common/child_process');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

for (const method of ['sync', 'callback', 'promises']) {
  const ancestor = tmpdir.resolve(method);
  const leaf = path.join(ancestor, 'nested', 'leaf');
  const script = `
    const assert = require('node:assert');
    const fs = require('node:fs');
    const path = require('node:path');
    const [leaf, allowed] = JSON.parse(process.argv[1]);
    const ancestor = path.dirname(path.dirname(leaf));
    async function create() {
      if (${JSON.stringify(method)} === 'sync') {
        return fs.mkdirSync(leaf, { recursive: true });
      }
      if (${JSON.stringify(method)} === 'callback') {
        return new Promise((resolve, reject) => {
          fs.mkdir(leaf, { recursive: true }, (err) => err ? reject(err) : resolve());
        });
      }
      return fs.promises.mkdir(leaf, { recursive: true });
    }
    (async () => {
      if (allowed) {
        await create();
        assert.strictEqual(fs.statSync(leaf).isDirectory(), true);
      } else {
        await assert.rejects(create, { code: 'ERR_ACCESS_DENIED' });
        assert.strictEqual(fs.existsSync(ancestor), false);
      }
    })().then(() => process.exitCode ??= 0);
  `;

  spawnSyncAndExitWithoutError(process.execPath, [
    '--permission', '--allow-fs-read=*', `--allow-fs-write=${leaf}`,
    '-e', script, JSON.stringify([leaf, false]),
  ]);
  assert.strictEqual(fs.existsSync(ancestor), false);

  spawnSyncAndExitWithoutError(process.execPath, [
    '--permission', '--allow-fs-read=*', `--allow-fs-write=${ancestor}/*`,
    '-e', script, JSON.stringify([leaf, true]),
  ]);
  assert.strictEqual(fs.statSync(leaf).isDirectory(), true);
}

const granted = tmpdir.resolve('relative');
fs.mkdirSync(granted);
spawnSyncAndExitWithoutError(process.execPath, [
  '--permission', '--allow-fs-read=*', `--allow-fs-write=${granted}/*`,
  '-e', `
    const fs = require('node:fs');
    process.chdir(process.argv[1]);
    fs.mkdirSync('a/b', { recursive: true });
    fs.promises.mkdir('c/d/e', { recursive: true });
  `, granted,
]);
assert.strictEqual(fs.statSync(path.join(granted, 'a/b')).isDirectory(), true);
assert.strictEqual(fs.statSync(path.join(granted, 'c/d/e')).isDirectory(), true);

const exact = tmpdir.resolve('relative-exact');
fs.mkdirSync(exact);
spawnSyncAndExitWithoutError(process.execPath, [
  '--permission', '--allow-fs-read=*',
  `--allow-fs-write=${path.join(exact, 'a/b')}`,
  '-e', `
    const assert = require('node:assert');
    const fs = require('node:fs');
    process.chdir(process.argv[1]);
    assert.throws(() => fs.mkdirSync('a/b', { recursive: true }), {
      code: 'ERR_ACCESS_DENIED',
    });
  `, exact,
]);
assert.strictEqual(fs.existsSync(path.join(exact, 'a')), false);

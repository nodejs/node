'use strict';

const common = require('../common');
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const { spawn } = require('node:child_process');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

async function run(name, wildcard, method = 'sync') {
  const dir = tmpdir.resolve(name);
  const file = path.join(dir, 'file');
  const script = `
    const assert = require('node:assert');
    const fs = require('node:fs');
    const dir = process.argv[1];
    const wildcard = process.argv[2] === 'true';
    const method = process.argv[3];
    fs.mkdirSync(dir);
    process.send('ready');
    process.once('message', async () => {
      if (wildcard) {
        fs.rmSync(dir, { recursive: true });
      } else if (method === 'promises') {
        await assert.rejects(fs.promises.rm(dir, { recursive: true }), {
          code: 'ERR_ACCESS_DENIED',
          permission: 'FileSystemWrite',
        });
      } else {
        assert.throws(() => fs.rmSync(dir, { recursive: true }), {
          code: 'ERR_ACCESS_DENIED',
          permission: 'FileSystemWrite',
        });
      }
      process.send('done');
    });
  `;
  const child = spawn(process.execPath, [
    '--permission', '--allow-fs-read=*',
    `--allow-fs-write=${dir}${wildcard ? '/*' : ''}`,
    '-e', script, dir, String(wildcard), method,
  ], { stdio: ['ignore', 'ignore', 'pipe', 'ipc'] });
  let stderr = '';
  child.stderr.setEncoding('utf8');
  child.stderr.on('data', (data) => { stderr += data; });

  await new Promise((resolve, reject) => {
    child.on('error', reject);
    child.on('message', (message) => {
      if (message === 'ready') {
        fs.writeFileSync(file, 'content');
        child.send('continue');
      } else if (message === 'done') {
        child.disconnect();
      }
    });
    child.on('exit', (code) => {
      if (code === 0) resolve();
      else reject(new Error(`Child exited with ${code}: ${stderr}`));
    });
  });

  assert.strictEqual(fs.existsSync(file), !wildcard);
  if (!wildcard) assert.strictEqual(fs.readFileSync(file, 'utf8'), 'content');
}

(async () => {
  await run('exact', false);
  await run('exact-promises', false, 'promises');
  await run('wildcard', true);

  if (!common.isWindows && process.getuid?.() !== 0) {
    const { spawnSyncAndExitWithoutError } = require('../common/child_process');
    const dir = tmpdir.resolve('unreadable');
    const locked = path.join(dir, 'locked');
    fs.mkdirSync(locked, { recursive: true });
    fs.writeFileSync(path.join(dir, 'keep'), 'content');
    fs.chmodSync(locked, 0o000);
    try {
      spawnSyncAndExitWithoutError(process.execPath, [
        '--permission', '--allow-fs-read=*', `--allow-fs-write=${dir}/*`,
        '-e', `
          const assert = require('node:assert');
          const fs = require('node:fs');
          assert.throws(() => fs.rmSync(process.argv[1], { recursive: true }), {
            code: 'ERR_ACCESS_DENIED',
            resource: process.argv[1],
          });
        `, dir,
      ]);
      assert.strictEqual(fs.existsSync(locked), true);
      assert.strictEqual(fs.readFileSync(path.join(dir, 'keep'), 'utf8'), 'content');
    } finally {
      if (fs.existsSync(locked)) fs.chmodSync(locked, 0o700);
    }

    const unreadable = tmpdir.resolve('unreadable-root');
    fs.mkdirSync(unreadable);
    fs.writeFileSync(path.join(unreadable, 'keep'), 'content');
    fs.chmodSync(unreadable, 0o000);
    try {
      spawnSyncAndExitWithoutError(process.execPath, [
        '--permission', '--allow-fs-read=*', `--allow-fs-write=${unreadable}/*`,
        '-e', `
          const assert = require('node:assert');
          const fs = require('node:fs');
          assert.throws(() => fs.rmSync(process.argv[1], { recursive: true }), {
            code: 'ERR_ACCESS_DENIED',
            resource: process.argv[1],
          });
        `, unreadable,
      ]);
    } finally {
      fs.chmodSync(unreadable, 0o700);
    }
    assert.strictEqual(fs.readFileSync(path.join(unreadable, 'keep'), 'utf8'), 'content');
  }
})().then(common.mustCall());

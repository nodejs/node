'use strict';

const common = require('../common');
const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

for (const method of ['sync', 'promises']) {
  const dir = tmpdir.resolve(method);
  const file = path.join(dir, 'file');

  const { status, stdout, stderr } = spawnSync(process.execPath, [
    '--permission-audit', '--allow-fs-read=*', `--allow-fs-write=${dir}`,
    '-e', `
      const dc = require('node:diagnostics_channel');
      const fs = require('node:fs');
      const path = require('node:path');
      const dir = process.argv[1];
      const msgs = [];
      dc.subscribe('node:permission-model:fs', (m) => msgs.push({
        permission: m.permission,
        resource: m.resource,
      }));
      fs.mkdirSync(dir);
      fs.writeFileSync(path.join(dir, 'file'), 'content');
      msgs.length = 0;
      (async () => {
        if (process.argv[2] === 'sync') {
          fs.rmSync(dir, { recursive: true });
        } else {
          await fs.promises.rm(dir, { recursive: true });
        }
        console.log(JSON.stringify(msgs));
      })();
    `, dir, method,
  ], { encoding: 'utf8' });

  assert.strictEqual(status, 0, stderr);
  const msgs = JSON.parse(stdout.trim());
  const expected = path.toNamespacedPath(file);
  assert.ok(msgs.some((m) =>
    m.permission === 'FileSystemWrite' && m.resource === expected), stdout);
  assert.strictEqual(fs.existsSync(dir), false);
}

if (!common.isWindows && process.getuid?.() !== 0) {
  for (const rootLocked of [false, true]) {
    const dir = tmpdir.resolve(rootLocked ? 'unreadable-root' : 'unreadable');
    const locked = rootLocked ? dir : path.join(dir, 'locked');
    fs.mkdirSync(locked, { recursive: true });
    fs.writeFileSync(path.join(dir, 'keep'), 'content');
    fs.chmodSync(locked, 0o000);
    try {
      const { status, stdout, stderr } = spawnSync(process.execPath, [
        '--permission-audit', '--allow-fs-read=*', `--allow-fs-write=${dir}/*`,
        '-e', `
          const assert = require('node:assert');
          const dc = require('node:diagnostics_channel');
          const fs = require('node:fs');
          const dir = process.argv[1];
          const msgs = [];
          dc.subscribe('node:permission-model:fs', (m) => msgs.push({
            permission: m.permission,
            resource: m.resource,
          }));
          assert.throws(() => fs.rmSync(dir, { recursive: true }), {
            code: process.platform === 'darwin' ? /^(EACCES|ENOTEMPTY)$/ : 'EACCES',
          });
          console.log(JSON.stringify(msgs));
        `, dir,
      ], { encoding: 'utf8' });
      assert.strictEqual(status, 0, stderr);
      const msgs = JSON.parse(stdout.trim());
      assert.ok(msgs.some((m) =>
        m.permission === 'FileSystemWrite' && m.resource === dir), stdout);
    } finally {
      fs.chmodSync(locked, 0o700);
    }
    if (rootLocked) {
      assert.strictEqual(fs.readFileSync(path.join(dir, 'keep'), 'utf8'), 'content');
    }
  }
}

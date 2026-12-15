'use strict';

require('../common');
const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

for (const method of ['sync', 'callback', 'promises']) {
  const ancestor = tmpdir.resolve(method);
  const leaf = path.join(ancestor, 'nested', 'leaf');
  const { status, stdout, stderr } = spawnSync(process.execPath, [
    '--permission-audit', '--allow-fs-read=*', `--allow-fs-write=${leaf}`,
    '-e', `
      const dc = require('node:diagnostics_channel');
      const fs = require('node:fs');
      const leaf = process.argv[1];
      const method = process.argv[2];
      const msgs = [];
      dc.subscribe('node:permission-model:fs', (m) => msgs.push({
        permission: m.permission,
        resource: m.resource,
      }));
      (async () => {
        if (method === 'sync') {
          fs.mkdirSync(leaf, { recursive: true });
        } else if (method === 'callback') {
          await new Promise((resolve, reject) => {
            fs.mkdir(leaf, { recursive: true },
                     (err) => err ? reject(err) : resolve());
          });
        } else {
          await fs.promises.mkdir(leaf, { recursive: true });
        }
        console.log(JSON.stringify(msgs));
      })();
    `, leaf, method,
  ], { encoding: 'utf8' });

  assert.strictEqual(status, 0, stderr);
  const msgs = JSON.parse(stdout.trim());
  const expected = path.toNamespacedPath(ancestor);
  assert.ok(msgs.some((m) =>
    m.permission === 'FileSystemWrite' && m.resource === expected), stdout);
  assert.strictEqual(fs.statSync(leaf).isDirectory(), true);
}

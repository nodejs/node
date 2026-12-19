'use strict';

require('../common');
const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

const source = tmpdir.resolve('source');
const dest = tmpdir.resolve('dest');
fs.mkdirSync(source);
fs.writeFileSync(path.join(source, 'file'), 'content');

const { status, stdout, stderr } = spawnSync(process.execPath, [
  '--permission-audit',
  `--allow-fs-read=${source}`,
  `--allow-fs-read=${dest}/*`,
  `--allow-fs-write=${dest}`,
  '-e', `
    const dc = require('node:diagnostics_channel');
    const fs = require('node:fs');
    const [source, dest] = JSON.parse(process.argv[1]);
    const msgs = [];
    dc.subscribe('node:permission-model:fs', (m) => msgs.push({
      permission: m.permission,
      resource: m.resource,
    }));
    fs.cpSync(source, dest, { recursive: true });
    console.log(JSON.stringify(msgs));
  `, JSON.stringify([source, dest]),
], { encoding: 'utf8' });

assert.strictEqual(status, 0, stderr);
const msgs = JSON.parse(stdout.trim());
assert.ok(msgs.some((m) =>
  m.permission === 'FileSystemWrite' &&
  m.resource === path.toNamespacedPath(path.join(dest, 'file'))), stdout);
assert.strictEqual(fs.readFileSync(path.join(dest, 'file'), 'utf8'), 'content');

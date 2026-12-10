'use strict';
const common = require('../common');
common.skipIfSQLiteMissing();
const assert = require('node:assert');

const code = `const sqlite = require('node:sqlite');
const db = new sqlite.Database(':memory:', { allowExtension: true });
db.loadExtension('nonexistent');`.replace(/\n/g, ' ');

common.spawnPromisified(
  process.execPath,
  ['--permission', '--eval', code],
).then(common.mustCall(({ code, stderr }) => {
  assert.match(stderr, /Error: Cannot load SQLite extensions when the permission model is enabled/);
  assert.match(stderr, /code: 'ERR_LOAD_SQLITE_EXTENSION'/);
  assert.strictEqual(code, 1);
}));

// In audit mode extensions can be enabled, and loading reaches SQLite after
// the file system read is published to the diagnostics channel.
const auditCode = `const dc = require('node:diagnostics_channel');
const sqlite = require('node:sqlite');
const msgs = [];
dc.subscribe('node:permission-model:fs', (m) => msgs.push(m.permission));
const db = new sqlite.Database(':memory:', { allowExtension: true });
try {
  db.loadExtension('nonexistent');
} catch (e) {
  console.log('CODE ' + e.code);
  console.log('MESSAGE ' + e.message);
}
console.log('AUDIT ' + JSON.stringify(msgs));`.replace(/\n/g, ' ');

common.spawnPromisified(
  process.execPath,
  ['--permission-audit', '--eval', auditCode],
).then(common.mustCall(({ code, stdout, stderr }) => {
  assert.strictEqual(code, 0, stderr);
  assert.match(stdout, /CODE ERR_LOAD_SQLITE_EXTENSION/);
  assert.doesNotMatch(stdout, /permission model is enabled/);
  assert.match(stdout, /AUDIT \["FileSystemRead"\]/);
}));

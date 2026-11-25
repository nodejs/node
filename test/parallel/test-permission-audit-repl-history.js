'use strict';

const common = require('../common');
const { isMainThread } = require('worker_threads');

if (!isMainThread) {
  common.skip('This test only works on a main thread');
}

common.skipIfInspectorDisabled();

const assert = require('assert');
const fs = require('fs');
const { spawnSync } = require('child_process');
const { test } = require('node:test');

const tmpdir = require('../common/tmpdir');
tmpdir.refresh();

const restricted = 'Access to FileSystemWrite is restricted';

function childScript(historyFile) {
  return `
  const fs = require('fs');
  const { PassThrough } = require('stream');
  const repl = require('repl');
  let out = '';
  const output = new PassThrough();
  output.on('data', (d) => { out += d; });
  const r = repl.start({
    terminal: true,
    useGlobal: true,
    input: new PassThrough(),
    output,
  });
  r.setupHistory({ filePath: ${JSON.stringify(historyFile)} }, () => {
    console.log('RESTRICTED ' + out.includes(${JSON.stringify(restricted)}));
    console.log('EXISTS ' + fs.existsSync(${JSON.stringify(historyFile)}));
    r.close();
  });
`;
}

function run(flag, name) {
  const historyFile = tmpdir.resolve(name);
  const { status, stdout, stderr } = spawnSync(
    process.execPath,
    [flag, '--allow-fs-read=*', '-e', childScript(historyFile)],
    { encoding: 'utf8' },
  );
  assert.strictEqual(status, 0, stderr);
  return stdout;
}

test('permission-audit persists the REPL history', () => {
  const stdout = run('--permission-audit', 'audit_history');
  assert.match(stdout, /RESTRICTED false/);
  assert.match(stdout, /EXISTS true/);
  assert.ok(fs.existsSync(tmpdir.resolve('audit_history')));
});

test('permission does not persist the REPL history without fs write', () => {
  const stdout = run('--permission', 'enforced_history');
  assert.match(stdout, /RESTRICTED true/);
  assert.match(stdout, /EXISTS false/);
});

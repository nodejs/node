// Flags: --permission --allow-fs-read=* --allow-child-process
'use strict';

const common = require('../common');
const { isMainThread } = require('worker_threads');

if (!isMainThread) {
  common.skip('This test only works on a main thread');
}

const assert = require('assert');
const { spawnSync } = require('child_process');

if (!common.isWindows) {
  common.skip('windows UNC path test');
}

{
  const { stdout, status } = spawnSync(process.execPath, [
    '--permission', '--allow-fs-write', 'C:\\\\', '-e',
    'console.log(process.permission.has("fs.write", "C:\\\\"))',
  ]);
  assert.strictEqual(stdout.toString(), 'true\n');
  assert.strictEqual(status, 0);
}

{
  const { stdout, status, stderr } = spawnSync(process.execPath, [
    '--permission', '--allow-fs-write="\\\\?\\C:\\"', '-e',
    'console.log(process.permission.has("fs.write", "C:\\\\"))',
  ]);
  assert.strictEqual(stdout.toString(), 'false\n', stderr.toString());
  assert.strictEqual(status, 0);
}

{
  const { stdout, status, stderr } = spawnSync(process.execPath, [
    '--permission', '--allow-fs-write', 'C:\\', '-e',
    `const path = require('path');
     console.log(process.permission.has('fs.write', path.toNamespacedPath('C:\\\\')))`,
  ]);
  assert.strictEqual(stdout.toString(), 'true\n', stderr.toString());
  assert.strictEqual(status, 0);
}

{
  const { stdout, status, stderr } = spawnSync(process.execPath, [
    '--permission', '--allow-fs-write', 'C:\\*', '-e',
    "console.log(process.permission.has('fs.write', '\\\\\\\\A\\\\C:\\Users'))",
  ]);
  assert.strictEqual(stdout.toString(), 'false\n', stderr.toString());
  assert.strictEqual(status, 0);
}

// Granting a UNC path in either form (\\server\share\* or \\?\UNC\server\share\*)
// allows both standard and extended-length UNC paths.
for (const grant of ['\\\\server\\share\\*', '\\\\?\\UNC\\server\\share\\*']) {
  const { stdout, status, stderr } = spawnSync(process.execPath, [
    '--permission', '--allow-fs-read', grant, '-e',
    `const path = require('path');
     const target = '\\\\\\\\server\\\\share\\\\file';
     console.log(process.permission.has('fs.read', target));
     console.log(process.permission.has('fs.read', path.toNamespacedPath(target)));`,
  ]);
  assert.strictEqual(stdout.toString(), 'true\ntrue\n', stderr.toString());
  assert.strictEqual(status, 0);
}

// Granting \\server\share\* does not allow other shares, servers, or drive paths.
{
  const { stdout, status, stderr } = spawnSync(process.execPath, [
    '--permission', '--allow-fs-read', '\\\\server\\share\\*', '-e',
    `console.log(process.permission.has('fs.read', '\\\\\\\\server\\\\other\\\\file'));
     console.log(process.permission.has('fs.read', '\\\\\\\\other\\\\share\\\\file'));
     console.log(process.permission.has('fs.read', 'C:\\\\Users\\\\file'));`,
  ]);
  assert.strictEqual(stdout.toString(), 'false\nfalse\nfalse\n', stderr.toString());
  assert.strictEqual(status, 0);
}

// Extended-length UNC paths must not bypass drive-letter grants (CVE-2024-37372).
{
  const { stdout, status, stderr } = spawnSync(process.execPath, [
    '--permission', '--allow-fs-write', 'C:\\*', '-e',
    `console.log(process.permission.has('fs.write', '\\\\\\\\?\\\\UNC\\\\C:\\\\Users'));
     console.log(process.permission.has('fs.write', '\\\\\\\\?\\\\UNC\\\\?\\\\C:\\\\Users'));`,
  ]);
  assert.strictEqual(stdout.toString(), 'false\nfalse\n', stderr.toString());
  assert.strictEqual(status, 0);
}

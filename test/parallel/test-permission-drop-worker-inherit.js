'use strict';

const common = require('../common');
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const { spawnSync } = require('child_process');
const { isMainThread } = require('worker_threads');

if (!isMainThread) {
  common.skip('This test only works on a main thread');
}

const tmpdir = require('../common/tmpdir');
tmpdir.refresh();

const readDir = tmpdir.resolve('read');
const writeDir = tmpdir.resolve('write');
const keepDir = tmpdir.resolve('keep');
fs.mkdirSync(readDir);
fs.mkdirSync(writeDir);
fs.mkdirSync(keepDir);
fs.writeFileSync(path.join(readDir, 'file.txt'), 'content');
fs.writeFileSync(path.join(keepDir, 'file.txt'), 'content');

// Runs `script` in a child process started with `flags`. The script defines
// `code`, which runs in a worker with `workerData`, and then calls
// `runWorkers()` to start that worker in several ways.
function runChild(flags, script) {
  const child = spawnSync(process.execPath, [
    '--permission',
    '--allow-worker',
    ...flags,
    '-e',
    `
      const assert = require('assert');
      const fs = require('fs');
      const path = require('path');
      const { Worker } = require('worker_threads');

      const readDir = ${JSON.stringify(readDir)};
      const writeDir = ${JSON.stringify(writeDir)};
      const keepDir = ${JSON.stringify(keepDir)};
      const workerData = { readDir, writeDir, keepDir };

      function run(source, options) {
        const worker = new Worker(source, { eval: true, ...options });
        worker.on('error', (err) => { throw err; });
        worker.on('exit', (exitCode) => assert.strictEqual(exitCode, 0));
      }

      function runWorkers(code) {
        // A default worker.
        run(code, { workerData });
        // A worker that only gets another environment.
        run(code, { workerData, env: { ...process.env } });
        // A worker started by a worker.
        run(\`
          const { Worker, workerData } = require('worker_threads');
          const worker = new Worker(workerData.code, {
            eval: true,
            workerData: workerData.workerData,
          });
          worker.on('error', (err) => { throw err; });
          worker.on('exit', (exitCode) => { process.exitCode = exitCode; });
        \`, { workerData: { code, workerData } });
      }

      ${script}
    `,
  ], { cwd: tmpdir.path });

  if (child.status !== 0) {
    console.error('stdout:', child.stdout?.toString());
    console.error('stderr:', child.stderr?.toString());
  }
  assert.strictEqual(child.status, 0);
}

// Dropping specific resources and whole scopes.
runChild([
  '--allow-child-process',
  `--allow-fs-read=${readDir}`,
  `--allow-fs-read=${keepDir}`,
  `--allow-fs-write=${writeDir}`,
], `
  assert.ok(process.permission.has('fs.read', readDir));
  assert.ok(process.permission.has('fs.write', writeDir));
  assert.ok(process.permission.has('child'));

  process.permission.drop('fs.read', readDir);
  process.permission.drop('fs.write', writeDir);
  process.permission.drop('child');

  runWorkers(\`
    const assert = require('assert');
    const fs = require('fs');
    const path = require('path');
    const { workerData } = require('worker_threads');
    const { readDir, writeDir, keepDir } = workerData;

    assert.ok(!process.permission.has('fs.read', readDir));
    assert.ok(!process.permission.has('fs.write', writeDir));
    assert.ok(!process.permission.has('child'));
    assert.throws(() => fs.readFileSync(path.join(readDir, 'file.txt')), {
      code: 'ERR_ACCESS_DENIED',
      permission: 'FileSystemRead',
    });
    assert.throws(() => fs.writeFileSync(path.join(writeDir, 'file.txt'), ''), {
      code: 'ERR_ACCESS_DENIED',
      permission: 'FileSystemWrite',
    });
    assert.throws(() => require('child_process').spawnSync(process.execPath), {
      code: 'ERR_ACCESS_DENIED',
      permission: 'ChildProcess',
    });

    // What has not been dropped is still granted.
    assert.ok(process.permission.has('worker'));
    assert.strictEqual(
      fs.readFileSync(path.join(keepDir, 'file.txt'), 'utf8'), 'content');
  \`);
`);

// Dropping a scope that was granted with a wildcard.
runChild(['--allow-fs-read=*'], `
  assert.ok(process.permission.has('fs.read'));

  process.permission.drop('fs.read');

  runWorkers(\`
    const assert = require('assert');
    const fs = require('fs');
    const path = require('path');
    const { workerData } = require('worker_threads');

    assert.ok(!process.permission.has('fs.read'));
    assert.ok(!process.permission.has('fs.read', workerData.keepDir));
    assert.throws(
      () => fs.readFileSync(path.join(workerData.keepDir, 'file.txt')), {
        code: 'ERR_ACCESS_DENIED',
        permission: 'FileSystemRead',
      });
  \`);
`);

// A relative reference is resolved against the working directory at the time
// of the drop, not the one the worker is created in.
runChild([
  `--allow-fs-read=${readDir}`,
  `--allow-fs-read=${keepDir}`,
], `
  process.permission.drop('fs.read', 'read');
  assert.ok(!process.permission.has('fs.read', readDir));
  process.chdir(keepDir);

  runWorkers(\`
    const assert = require('assert');
    const fs = require('fs');
    const path = require('path');
    const { workerData } = require('worker_threads');
    const { readDir, keepDir } = workerData;

    assert.strictEqual(process.cwd(), keepDir);
    assert.ok(!process.permission.has('fs.read', readDir));
    assert.throws(() => fs.readFileSync(path.join(readDir, 'file.txt')), {
      code: 'ERR_ACCESS_DENIED',
      permission: 'FileSystemRead',
    });
    assert.strictEqual(
      fs.readFileSync(path.join(keepDir, 'file.txt'), 'utf8'), 'content');
  \`);
`);

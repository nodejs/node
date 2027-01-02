'use strict';

// Tests that --report-on-process-timeout completes the report even if writing
// it takes longer than the process has to exit after --process-timeout expired.

const common = require('../common');
if (common.isWindows) common.skip('no mkfifo on Windows');

const assert = require('assert');
const fs = require('fs');
const { spawn, spawnSync } = require('child_process');
const { text } = require('stream/consumers');
const { setTimeout: sleep } = require('timers/promises');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

// Opening a FIFO for writing blocks until it is opened for reading, which
// makes writing the report take exactly as long as this test wants it to.
const fifo = tmpdir.resolve('report.fifo');
const { error, status } = spawnSync('mkfifo', [fifo]);
if (error?.code === 'ENOENT') common.skip('missing mkfifo');
assert.ifError(error);
assert.strictEqual(status, 0);

const child = spawn(process.execPath, [
  '--process-timeout=100ms',
  '--report-on-process-timeout',
  `--report-filename=${fifo}`,
  '-e', 'setInterval(() => {}, 1000)',
], { stdio: ['ignore', 'ignore', 'pipe'] });

let stderr = '';
child.stderr.setEncoding('utf8');

child.stderr.on('data', (chunk) => { stderr += chunk; });

child.stderr.once('data', common.mustCall(async () => {
  // The process is forced to exit if it takes more than 5 seconds to do so, but
  // that does not include the time for writing the report, which is limited to
  // 30 seconds.
  await sleep(6000);
  // Opening the FIFO would block forever if the process had exited.
  assert.strictEqual(child.exitCode, null, stderr);
  const report = JSON.parse(await text(fs.createReadStream(fifo)));
  assert.strictEqual(report.header.trigger, 'ProcessTimeout');
}));

child.on('close', common.mustCall((code, signal) => {
  assert.strictEqual(signal, null);
  assert.strictEqual(code, 124, stderr);
  assert.match(stderr, /Process timed out after 100ms/);
  assert.match(stderr, /^Node\.js report completed$/m);
  assert.doesNotMatch(stderr, /Forcing exit/);
}));

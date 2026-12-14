'use strict';
const common = require('../common');
const assert = require('assert');
const { spawn } = require('child_process');
const { Worker, parentPort, workerData } = require('worker_threads');

if (workerData === 'ordinary') {
  for (const message of [null, undefined, 42, 'hello', {}, []])
    parentPort.postMessage(message);
  return;
}

if (workerData === 'reports') {
  parentPort.postMessage({ 'watch:require': ['ignored'] });
  parentPort.postMessage({ 'watch:require': ['dep.js'], 'watch:import': ['file:///dep.mjs'] });
  parentPort.postMessage({ 'watch:require': ['disabled'] });
  return;
}

if (process.argv[2] === 'child') {
  // Trace only the receiving thread.
  const worker = new Worker(__filename, { execArgv: [], workerData: 'ordinary' });
  worker.on('message', common.mustCall(6));
  return;
}

if (process.argv[2] === 'restore') {
  // Do not cache the value from a temporary replacement of process.env.
  const worker = new Worker(__filename, { workerData: 'reports', env: {} });
  const original = process.env;
  original.WATCH_REPORT_DEPENDENCIES = '1';
  process.env = {};
  let count = 0;
  worker.on('message', common.mustCall(() => {
    if (++count === 1) {
      process.env = original;
    } else if (count === 2) {
      delete process.env.WATCH_REPORT_DEPENDENCIES;
    }
  }, 3));
  return;
}

const env = { ...process.env, WATCH_REPORT_DEPENDENCIES: undefined };
for (const ipc of [false, true]) {
  const child = spawn(process.execPath, ['--trace-env-js-stack', __filename, 'child'], {
    env,
    stdio: ['ignore', 'ignore', 'pipe', ipc ? 'ipc' : 'ignore'],
  });
  let stderr = '';
  child.stderr.setEncoding('utf8');
  child.stderr.on('data', (chunk) => { stderr += chunk; });
  child.on('close', common.mustCall((code) => {
    assert.strictEqual(code, 0, stderr);
    assert.match(stderr, /\[--trace-env\] get /);
    // Exclude reads by the module loaders during startup.
    const reads = stderr.split('[--trace-env]').filter((entry) =>
      entry.includes('get "WATCH_REPORT_DEPENDENCIES"') &&
      entry.includes('node:internal/worker:'));
    assert.strictEqual(reads.length, 0);
  }));
}

const child = spawn(process.execPath, [__filename, 'restore'], {
  env,
  stdio: ['ignore', 'ignore', 'inherit', 'ipc'],
});
const reports = [];
child.on('message', (message) => reports.push(message));
child.on('close', common.mustCall((code) => {
  assert.strictEqual(code, 0);
  assert.deepStrictEqual(reports, [
    { 'watch:require': ['dep.js'] },
    { 'watch:import': ['file:///dep.mjs'] },
  ]);
}));

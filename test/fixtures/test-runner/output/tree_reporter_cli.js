'use strict';
require('../../../common');
const fixtures = require('../../../common/fixtures');
const spawn = require('node:child_process').spawn;

const child = spawn(
  process.execPath,
  [
    '--no-warnings',
    '--test-reporter', 'tree',
    '--test',
    fixtures.path('test-runner/output/output.js'),
  ],
  { stdio: 'pipe' },
);

child.stdout.pipe(process.stdout);
child.stderr.pipe(process.stderr);

child.on('error', (err) => {
  throw err;
});

child.on('exit', (code, signal) => {
  if (signal) {
    process.kill(process.pid, signal);
    return;
  }

  process.exitCode = code ?? 1;
});

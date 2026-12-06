// This tests that --build-sea accepts comments and trailing commas in the
// config file.

'use strict';

require('../common');
const tmpdir = require('../common/tmpdir');
const { skipIfBuildSEAIsNotSupported } = require('../common/sea');
const { writeFileSync } = require('fs');
const { spawnSyncAndAssert } = require('../common/child_process');

skipIfBuildSEAIsNotSupported();

tmpdir.refresh();
const config = tmpdir.resolve('comments.json');
writeFileSync(config, `
// The "main" field is commented out.
{
  /* "main": "main.js", */
  "output": "sea", // Trailing comma follows.
}
`, 'utf8');
spawnSyncAndAssert(
  process.execPath,
  ['--build-sea', config], {
    cwd: tmpdir.path,
  }, {
    status: 1,
    stderr: /"main" field of .*comments\.json is not a non-empty string/,
  });

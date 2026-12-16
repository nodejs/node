'use strict';
const common = require('../common');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawnAndAssert } = require('../common/assertSnapshot');

// spawnAndAssert must record a non-zero exit code / terminating signal in
// the snapshot so that a fixture printing the expected output but exiting
// incorrectly does not pass. Successful runs keep their existing snapshot
// format (no footer).

const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'assert-snapshot-exit-'));

function writeFixture(name, source, snapshot) {
  const filename = path.join(tmpDir, `${name}.js`);
  fs.writeFileSync(filename, source);
  fs.writeFileSync(path.join(tmpDir, `${name}.snapshot`), snapshot);
  return filename;
}

(async () => {
  const ok = writeFixture('ok', "console.log('hello');\n", 'hello\n');
  await spawnAndAssert(ok);

  const failing = writeFixture(
    'failing',
    "console.log('hello');\nprocess.exitCode = 3;\n",
    'hello\n\n\nexit code: 3\n',
  );
  await spawnAndAssert(failing);

  // The same output without the exit-code footer must not match.
  const failingNoFooter = writeFixture(
    'failing-no-footer',
    "console.log('hello');\nprocess.exitCode = 3;\n",
    'hello\n',
  );
  await assert.rejects(spawnAndAssert(failingNoFooter), assert.AssertionError);

  // The footer is appended after the transform, so a transform that
  // rewrites the whole output cannot drop the exit status.
  await spawnAndAssert(
    writeFixture(
      'failing-transformed',
      "console.log('hello');\nprocess.exitCode = 3;\n",
      'transformed\n\nexit code: 3\n',
    ),
    () => 'transformed',
  );

  if (!common.isWindows) {
    const signalled = writeFixture(
      'signalled',
      "console.log('bye');\nprocess.kill(process.pid, 'SIGTERM');\n",
      'bye\n\n\nexit signal: SIGTERM\n',
    );
    await spawnAndAssert(signalled);

    // The pseudo-tty helper propagates the child's exit status when
    // spawnAndAssert asks it to.
    await spawnAndAssert(failing, (x) => x, { tty: true });
    await spawnAndAssert(signalled, (x) => x, { tty: true });
  }
})().then(common.mustCall());

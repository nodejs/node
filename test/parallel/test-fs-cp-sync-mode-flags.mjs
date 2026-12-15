// This tests that cpSync copies a nested folder structure with mode flags.
// This test is based on fs.promises.copyFile() with `COPYFILE_FICLONE_FORCE`.
import { mustNotMutateObjectDeep } from '../common/index.mjs';
import { nextdir, assertDirEquivalent } from '../common/fs.js';
import assert from 'node:assert';
import { cpSync, constants, mkdirSync } from 'node:fs';
import tmpdir from '../common/tmpdir.js';
import fixtures from '../common/fixtures.js';

tmpdir.refresh();

const src = fixtures.path('copy/kitchen-sink');
const allowedErrCodes = new Set(['ENOTSUP', 'ENOTTY', 'ENOSYS', 'EXDEV']);

function runCopy(setupDest, expectedSyscall, filter) {
  const dest = nextdir();
  setupDest(dest);
  const options = {
    recursive: true,
    mode: constants.COPYFILE_FICLONE_FORCE,
  };
  if (filter) {
    options.filter = filter;
  }
  try {
    cpSync(src, dest, mustNotMutateObjectDeep(options));
  } catch (err) {
    // If the platform does not support `COPYFILE_FICLONE_FORCE` operation,
    // it should enter this path.
    assert.strictEqual(err.syscall, expectedSyscall);
    assert(allowedErrCodes.has(err.code), `Unexpected error code: ${err.code}`);
    return `${err.code} ${err.syscall}`;
  }
  // If the platform supports `COPYFILE_FICLONE_FORCE` operation,
  // it should reach to here.
  assertDirEquivalent(src, dest);
  return 'copied';
}

// The mode flags must take effect whether or not a filter is given:
// fresh destination, existing empty directory, and existing files.
const cases = [
  [() => {}, 'copyfile'],
  [(dest) => mkdirSync(dest), 'copyfile'],
  [(dest) => cpSync(src, dest, { recursive: true }), 'cp'],
];

for (const [setupDest, expectedSyscall] of cases) {
  assert.strictEqual(
    runCopy(setupDest, expectedSyscall),
    runCopy(setupDest, expectedSyscall, () => true),
  );
}

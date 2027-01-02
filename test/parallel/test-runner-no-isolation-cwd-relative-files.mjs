// Relative test files must be resolved against the cwd option of run(),
// and not against the current working directory of the process.
import { mustCall, mustNotCall } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import { run } from 'node:test';

const cwd = fixtures.path('test-runner', 'cwd-no-isolation');
assert.notStrictEqual(process.cwd(), cwd);

const stream = run({
  cwd,
  files: ['empty.cjs', 'file-path.cjs'],
  isolation: 'none',
});

const files = { __proto__: null };
stream.on('test:fail', mustNotCall());
stream.on('test:pass', mustCall(({ name, file }) => {
  files[name] = file;
}, 2));
for await (const _ of stream);

assert.deepStrictEqual(files, {
  '__proto__': null,
  // The placeholder test of a file without tests is located in that file.
  'empty.cjs': fixtures.path('test-runner', 'cwd-no-isolation', 'empty.cjs'),
  // The test itself asserts that context.filePath is the test file.
  'filePath': fixtures.path('test-runner', 'cwd-no-isolation', 'file-path.cjs'),
});

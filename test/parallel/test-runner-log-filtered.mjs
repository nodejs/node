// Flags: --no-warnings
import * as common from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import { spawn, spawnSync } from 'node:child_process';
import { once } from 'node:events';
import { suite, test } from 'node:test';

const fixture = fixtures.path('test-runner', 'log-events', 'filtered.mjs');
const reporter = fixtures.fileURL('test-runner', 'log-events', 'reporter.mjs').href;

// Every log of the fixture, in the order of the calls.
const allLogs = [
  'filtered: from the suite context',
  'filtered: from getTestContext()',
  'kept: first',
  'kept: second',
  'kept inner: nested',
  'kept nested async: before await',
  'parent of a match: kept because of its child',
  'filtered nested: parent is filtered out',
  'kept async: before await',
  'filtered async: before await',
  'filtered throws: before the error',
  'kept never started: still reported',
  'kept async: after await',
  'filtered async: after await',
  'filtered async throws: before the error',
  'kept: from a before hook',
  'child: from a test',
];

// Errors are never filtered out.
const keptLogs = allLogs.filter((log) => !log.startsWith('filtered') || log.includes('throws'));

const filters = [
  ['no filters', [], allLogs],
  ['tag filter', ['--experimental-test-tag-filter=x'], keptLogs],
  ['name pattern', ['--test-name-pattern=kept'], keptLogs],
  ['skip pattern', ['--test-skip-pattern=filtered'], keptLogs],
  ['only', ['--test-only'], keptLogs],
];

for (const isolation of ['process', 'none']) {
  suite(`--test-isolation=${isolation}`, { concurrency: true }, () => {
    for (const [title, args, expected] of filters) {
      test(title, () => {
        const child = spawnSync(process.execPath, [
          '--test',
          `--test-isolation=${isolation}`,
          `--test-reporter=${reporter}`,
          ...args,
          fixture,
        ]);
        const events = child.stdout.toString().trim().split('\n').map((line) => JSON.parse(line));
        const logs = events.filter((event) => event.type === 'test:log');

        assert.deepStrictEqual(logs.map((log) => `${log.name}: ${log.message}`), expected);
        assert.deepStrictEqual(logs.find((log) => log.message === 'first').data,
                               { attempt: 1 });

        // Logs from suite bodies come before anything is enqueued, apart from
        // the test files themselves.
        const lastBodyLog = events.findLastIndex((event) => event.message === 'before the error');
        const firstSuite = events.findIndex((event) => event.type === 'test:enqueue' && event.name.startsWith('kept'));
        assert(lastBodyLog < firstSuite);
      });
    }
  });
}

suite('a suite body that never finishes', { concurrency: true }, () => {
  const hanging = fixtures.path('test-runner', 'log-events', 'hanging.mjs');

  function run(t, isolation) {
    const child = spawn(process.execPath, [
      '--test',
      `--test-isolation=${isolation}`,
      `--test-reporter=${reporter}`,
      hanging,
    ]);
    // Do not leave the child behind if an assertion fails.
    t.after(() => child.kill());
    let stdout = '';
    child.stdout.setEncoding('utf8').on('data', (chunk) => { stdout += chunk; });
    return { child, stdout: () => stdout };
  }

  test('does not delay its logs when nothing is filtering', async (t) => {
    const { child, stdout } = run(t, 'process');
    while (!stdout().includes('before hanging')) {
      await once(child.stdout, 'data');
    }
    child.kill();
    await once(child, 'close');
  });

  // Windows cannot send SIGINT to a child process.
  test('has its held logs emitted on interrupt', { skip: common.isWindows }, async (t) => {
    const { child, stdout } = run(t, 'none');
    // The fixture writes to stderr once it has logged.
    await once(child.stderr, 'data');
    child.kill('SIGINT');
    await once(child, 'close');
    assert.match(stdout(), /before hanging/);
  });
});

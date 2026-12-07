'use strict';
// Checks failure-rerun persistence of repeated tests: failed groups execute
// again in full, and successful groups replay one saved result, stored in the
// same format as a test that runs once.
const common = require('../common');
const tmpdir = require('../common/tmpdir');
const fixtures = require('../common/fixtures');
const assert = require('node:assert');
const { readFileSync, existsSync, rmSync, writeFileSync } = require('node:fs');
const { relative } = require('node:path');
const { describe, it } = require('node:test');

tmpdir.refresh();
let fileCount = 0;

function fixture(name) {
  return fixtures.path('test-runner', 'repeat', name);
}

function counts(log) {
  const result = { __proto__: null };
  if (!existsSync(log)) return result;
  for (const line of readFileSync(log, 'utf8').split('\n')) {
    if (line) result[line] = (result[line] ?? 0) + 1;
  }
  return result;
}

function createRunner(file, isolation = 'process', initialState) {
  const state = tmpdir.resolve(`state-${fileCount++}.json`);
  if (initialState !== undefined) {
    writeFileSync(state, JSON.stringify(initialState, null, 2));
  }
  return async (args = [], env = {}) => {
    const log = tmpdir.resolve(`log-${fileCount++}.txt`);
    const junit = tmpdir.resolve(`junit-${fileCount++}.xml`);
    rmSync(log, { force: true });
    const result = await common.spawnPromisified(process.execPath, [
      '--test', `--test-isolation=${isolation}`, '--test-rerun-failures', state,
      '--test-reporter=spec', '--test-reporter-destination=stdout',
      '--test-reporter=junit', `--test-reporter-destination=${junit}`,
      ...args, fixture(file),
    ], { cwd: fixtures.path(), env: { ...process.env, REPEAT_LOG: log, ...env } });
    return {
      ...result,
      counts: { ...counts(log) },
      junit: readFileSync(junit, 'utf8'),
      state: JSON.parse(readFileSync(state, 'utf8')),
    };
  };
}

function key(file, line, column) {
  return `${relative(fixtures.path(), fixture(file))}:${line}:${column}`.replaceAll('\\', '/');
}

const groupKey = key('rerun.js', 8, 1);
const descendantKey = key('rerun.js', 10, 11);
const passingKey = key('rerun.js', 16, 1);
// The fields of a saved record, unchanged by test repetition.
const recordFields = ['name', 'children', 'passed_on_attempt', 'duration_ms'];

function assertRecordFormat(saved) {
  for (const record of Object.values(saved)) {
    assert.deepStrictEqual(Object.keys(record), recordFields);
  }
}

function normalizeKeys(state) {
  const attempt = state.at(-1);
  const result = { __proto__: null };
  for (const key of Object.keys(attempt)) result[key.replaceAll('\\', '/')] = attempt[key];
  return result;
}

for (const isolation of ['process', 'none']) {
  describe(`failure rerun of repeated tests with isolation=${isolation}`, () => {
    it('reruns failed groups in full and replays successful groups once', async () => {
      const run = createRunner('rerun.js', isolation);
      let result = await run(['--experimental-test-repeat=3'], { FAIL_ONCE: '1' });
      assert.strictEqual(result.code, 1);
      assert.deepStrictEqual(result.counts, {
        'group': 3, 'descendant': 3, 'passing-group': 3, 'nested-test': 3,
      });
      let saved = normalizeKeys(result.state);
      assertRecordFormat(saved);
      // A failed group saves nothing, not even its descendants that passed.
      assert.strictEqual(saved[groupKey], undefined);
      assert.strictEqual(saved[descendantKey], undefined);
      // A successful group saves its first execution, like a test that runs once.
      assert.strictEqual(saved[passingKey].name, 'passing group');
      assert.deepStrictEqual(saved[passingKey].children.map((child) => child.name),
                             ['skipped child', 'nested suite']);
      assert.strictEqual(Object.keys(saved).length, 4);

      // Every execution of the failed group, and its descendants, runs again.
      result = await run(['--experimental-test-repeat=3'], { FAIL_ONCE: '1' });
      assert.strictEqual(result.code, 0);
      assert.deepStrictEqual(result.counts, { 'group': 3, 'descendant': 3 });
      assert.match(result.stdout, /✔ passing group \([\d.]+ms\) \(passed on attempt 0\)/);
      assert.doesNotMatch(result.stdout, /passing group \[/);
      assert.match(result.stdout, /ℹ tests 10\n/);
      for (let i = 1; i <= 3; i++) {
        assert.match(result.junit, new RegExp(`<testsuite name="group \\[${i}/3\\]"`));
      }
      assert.doesNotMatch(result.junit, /passing group \[/);
      assert.strictEqual(result.junit.match(/<testcase name="descendant"/g).length, 3);
      assertRecordFormat(normalizeKeys(result.state));

      // A larger count does not execute successful groups again.
      result = await run(['--experimental-test-repeat=5']);
      assert.strictEqual(result.code, 0);
      assert.deepStrictEqual(result.counts, {});
      assert.match(result.stdout, /✔ group \([\d.]+ms\) \(passed on attempt 1\)/);
      assert.doesNotMatch(result.stdout, /\[\d+\/\d+\]/);
      assert.strictEqual(result.junit.match(/<testcase name="descendant"/g).length, 1);

      // A smaller count replays the same saved results.
      result = await run(['--experimental-test-repeat=1']);
      assert.strictEqual(result.code, 0);
      assert.deepStrictEqual(result.counts, {});
      assert.match(result.stdout, /✔ passing group \([\d.]+ms\) \(passed on attempt 0\)/);
      saved = normalizeKeys(result.state);
      assertRecordFormat(saved);
      assert.strictEqual(saved[groupKey].name, 'group');
      assert.strictEqual(saved[passingKey].name, 'passing group');
    });
  });
}

describe('failure rerun count changes', () => {
  it('executes a failed group once when the count becomes 1', async () => {
    const run = createRunner('rerun.js');
    await run(['--experimental-test-repeat=3'], { FAIL_ONCE: '1' });
    const result = await run(['--experimental-test-repeat=1']);
    assert.strictEqual(result.code, 0);
    assert.deepStrictEqual(result.counts, { 'group': 1, 'descendant': 1 });
  });

  it('executes the new count of a failed group', async () => {
    const run = createRunner('rerun.js');
    await run(['--experimental-test-repeat=3'], { FAIL_ONCE: '1' });
    const result = await run(['--experimental-test-repeat=5']);
    assert.strictEqual(result.code, 0);
    assert.deepStrictEqual(result.counts, { 'group': 5, 'descendant': 5 });
  });

  it('runs all descendants when a failed singleton parent becomes repeated', async () => {
    let run = createRunner('rerun-parent.js');
    let result = await run();
    assert.deepStrictEqual(result.counts, { 'parent': 1, 'child': 1 });
    result = await run(['--experimental-test-repeat=3']);
    assert.strictEqual(result.code, 0);
    assert.deepStrictEqual(result.counts, { 'parent': 3, 'child': 3 });

    // An ordinary rerun of the singleton parent still replays its child.
    run = createRunner('rerun-parent.js');
    await run();
    result = await run();
    assert.strictEqual(result.code, 0);
    assert.deepStrictEqual(result.counts, { 'parent': 1 });
  });

  it('replays one result for a legacy singleton success', async () => {
    const run = createRunner('root.js');
    let result = await run();
    assert.deepStrictEqual(result.counts, { 'root-default': 1 });
    result = await run(['--experimental-test-repeat=3']);
    assert.strictEqual(result.code, 0);
    assert.deepStrictEqual(result.counts, {});
    assert.match(result.stdout, /✔ root-default \([\d.]+ms\) \(passed on attempt 0\)/);
    assert.match(result.stdout, /ℹ tests 1\n/);
  });

  it('does not compensate parent plans for replayed groups', async () => {
    const run = createRunner('rerun-plan.js');
    let result = await run([], { CHILD_REPEAT: '3' });
    assert.strictEqual(result.code, 1);
    assert.deepStrictEqual(result.counts, { child: 3 });
    result = await run([], { CHILD_REPEAT: '5' });
    assert.strictEqual(result.code, 1);
    assert.deepStrictEqual(result.counts, {});
    // The saved group replays one result: 1 assertion, child and sibling.
    assert.match(result.stdout, /plan expected 7 assertions but received 3/);
    assert.match(result.stdout, /✔ child \([\d.]+ms\) \(passed on attempt 0\)/);
  });
});

describe('failure rerun of tests declared at a shared location', () => {
  // The children of both parents in rerun-shared.js are declared at line 7.
  it('executes a failing child when its group count becomes 1', async () => {
    const run = createRunner('rerun-shared.js');
    let result = await run([], { FIRST_REPEAT: '3', FAIL_CHILD: 'first child' });
    assert.strictEqual(result.code, 1);
    // The child of the other parent passed and is saved; it must not be
    // replayed in place of the failing child.
    result = await run([], { FAIL_CHILD: 'first child' });
    assert.strictEqual(result.code, 1);
    assert.deepStrictEqual(result.counts, { 'first child': 1 });
    assert.match(result.stdout, /✖ first child/);
  });

  it('executes a failing child when a group count becomes greater than 1', async () => {
    const run = createRunner('rerun-shared.js');
    let result = await run([], { FAIL_FIRST_ONCE: '1', FAIL_CHILD: 'second child' });
    assert.strictEqual(result.code, 1);
    result = await run([], {
      FIRST_REPEAT: '3', FAIL_FIRST_ONCE: '1', FAIL_CHILD: 'second child',
    });
    assert.strictEqual(result.code, 1);
    assert.deepStrictEqual(result.counts, { 'first child': 3, 'second child': 1 });
    assert.match(result.stdout, /✖ second child/);
  });

  it('replays a state file written without test repetition', async () => {
    // The format written before test repetition was added, with keys relative
    // to the current working directory.
    const file = fixture('rerun-shared.js');
    const nativeKey = (line, column) => `${relative(fixtures.path(), file)}:${line}:${column}`;
    const childData = (name, testId, parentId) => ({
      nesting: 1, name, testId, parentId, tags: [], line: 7, column: 12, file, entryFile: file,
    });
    const run = createRunner('rerun-shared.js', 'process', [{
      [nativeKey(7, 12)]: {
        name: 'first child', children: [], passed_on_attempt: 0, duration_ms: 1,
      },
      [nativeKey(15, 1)]: {
        name: 'first', children: [childData('first child', 3, 1)], passed_on_attempt: 0, duration_ms: 2,
      },
      [`${nativeKey(7, 12)}:(1)`]: {
        name: 'second child', children: [], passed_on_attempt: 0, duration_ms: 1,
      },
      [nativeKey(22, 1)]: {
        name: 'second', children: [childData('second child', 4, 2)], passed_on_attempt: 0, duration_ms: 2,
      },
    }]);
    const result = await run(['--experimental-test-repeat=3'], { FIRST_REPEAT: '3' });
    assert.strictEqual(result.code, 0);
    assert.deepStrictEqual(result.counts, {});
    assert.match(result.stdout, /✔ first \([\d.]+ms\) \(passed on attempt 0\)/);
    assert.match(result.stdout, /✔ second \([\d.]+ms\) \(passed on attempt 0\)/);
    assert.match(result.stdout, /ℹ tests 4\n/);
    assertRecordFormat(normalizeKeys(result.state));
  });
});

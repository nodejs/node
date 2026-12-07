'use strict';
// Checks the test runner `repeat` option: count resolution, scheduling,
// hooks, plans, failures, skips, events, and built-in reporter output.
const common = require('../common');
const tmpdir = require('../common/tmpdir');
const fixtures = require('../common/fixtures');
const assert = require('node:assert');
const { readFileSync, existsSync } = require('node:fs');
const { spawn } = require('node:child_process');
const { once } = require('node:events');
const { describe, it } = require('node:test');

tmpdir.refresh();
let logCount = 0;

function fixture(name) {
  return fixtures.path('test-runner', 'repeat', name);
}

function readCounts(file) {
  const counts = { __proto__: null };
  if (!existsSync(file)) return counts;
  for (const line of readFileSync(file, 'utf8').split('\n')) {
    if (line) counts[line] = (counts[line] ?? 0) + 1;
  }
  return counts;
}

function summary(stdout) {
  const result = {};
  for (const key of ['tests', 'suites', 'pass', 'fail', 'cancelled', 'skipped', 'todo']) {
    result[key] = Number(stdout.match(new RegExp(`^# ${key} (\\d+)$`, 'm'))?.[1]);
  }
  return result;
}

async function runTest(file, args = [], { isolation = 'process', reporter = 'tap' } = {}) {
  const log = tmpdir.resolve(`log-${logCount++}.txt`);
  const result = await common.spawnPromisified(process.execPath, [
    '--test', `--test-isolation=${isolation}`, `--test-reporter=${reporter}`, ...args, fixture(file),
  ], { env: { ...process.env, REPEAT_LOG: log } });
  return { ...result, counts: readCounts(log), summary: summary(result.stdout) };
}

async function collectEvents(file, isolation, repeat, execArgs = []) {
  const log = tmpdir.resolve(`log-${logCount++}.txt`);
  const { code, stdout, stderr } = await common.spawnPromisified(process.execPath, [
    ...execArgs, fixture('collect-events.mjs'), fixture(file), isolation, String(repeat),
  ], { env: { ...process.env, REPEAT_LOG: log } });
  assert.strictEqual(code, 0, stderr);
  return { events: JSON.parse(stdout), counts: readCounts(log) };
}

for (const isolation of ['process', 'none']) {
  describe(`repeat with isolation=${isolation}`, () => {
    it('resolves counts through suites, tests, and test bodies', async () => {
      for (const [args, rootCount] of [[[], 1], [['--experimental-test-repeat=2'], 2]]) {
        const { code, counts, summary } = await runTest('precedence.js', args, { isolation });
        assert.strictEqual(code, 0);
        assert.deepStrictEqual({ ...counts }, {
          'root-default': rootCount,
          'inherits': 3,
          'explicit1': 1,
          'explicit2': 2,
          'inner': 2,
          'nested-inherits': 3,
          'parent': 3,
          'child-default': 3,
          'child-explicit': 6,
          'global-in-body': 3,
          'suite-before': 3,
          'suite-child': 6,
          'suite-after': 3,
          'implicit-child': 3,
          'single-child': 1,
        });
        assert.strictEqual(summary.fail, 0);
      }
    });

    it('resolves the root count from the CLI and run()', async () => {
      const table = [
        [[], 'absent', 1],
        [[], 'undefined', 1],
        [['--experimental-test-repeat=3'], 'absent', 3],
        [['--experimental-test-repeat=3'], 'undefined', 3],
        [['--experimental-test-repeat=3'], 2, 2],
        [['--experimental-test-repeat=3'], 1, 1],
        [[], 2, 2],
      ];
      for (const [execArgs, apiRepeat, expected] of table) {
        const { counts } = await collectEvents('root.js', isolation, apiRepeat, execArgs);
        assert.strictEqual(counts['root-default'], expected,
                           `${execArgs} / ${apiRepeat}`);
      }
    });

    it('runs hooks and keeps execution state separate', async () => {
      const { code, counts } = await runTest('hooks-state.js', [], { isolation });
      assert.strictEqual(code, 0);
      assert.deepStrictEqual({ ...counts }, {
        'before': 1,
        'beforeEach': 5,
        'body': 3,
        'own-after': 3,
        'afterEach': 5,
        'callback': 2,
        'after': 1,
      });
    });

    it('counts every execution in the parent plan', async () => {
      const { stdout } = await runTest('plan.js', [], { isolation });
      assert.match(stdout, /not ok \d+ - plan too small/);
      assert.match(stdout, /plan expected 2 assertions but received 4/);
      assert.match(stdout, /^ok \d+ - plan matches/m);
      assert.match(stdout, /^ok \d+ - captured parent context/m);
      assert.match(stdout, /^ok \d+ - skipped children count/m);
      const lateResults = (name) => {
        const section = stdout.slice(stdout.indexOf(`# Subtest: ${name}`));
        return [...section.matchAll(/^ {4}(ok|not ok) \d+ - late/gm)].slice(0, 3).map((m) => m[1]);
      };
      assert.deepStrictEqual(lateResults('plan wait repeated'), lateResults('plan wait ordinary'));
      assert.match(stdout, /^(not )?ok \d+ - plan wait repeated/m);
    });

    it('continues after failures and applies skip, todo, and xfail rules', async () => {
      const { code, counts, summary, stdout } = await runTest('failure.js', [], { isolation });
      assert.strictEqual(code, 1);
      assert.strictEqual(counts['fails-middle'], 3);
      assert.strictEqual(counts['runtime-skip-body'], 2);
      assert.strictEqual(counts.never, undefined);
      assert.strictEqual(counts['after-await'], 1);
      assert.match(stdout, /not ok \d+ - fails middle \[2\/3\]/);
      assert.match(stdout, /^ok \d+ - fails middle \[3\/3\]/m);
      assert.match(stdout, /# SKIP one execution/);
      // 3 + 2 + 2 + 3 + 3 + 2 tests, plus a parent with 2 children.
      assert.deepStrictEqual(summary, {
        tests: 18, suites: 0, pass: 6, fail: 4, cancelled: 0, skipped: 6, todo: 2,
      });
    });

    it('shares the parent concurrency limit with ordinary siblings', async () => {
      const { code, counts, stderr } = await runTest('concurrency.js', [], { isolation });
      assert.strictEqual(code, 0, stderr);
      assert.doesNotMatch(stderr, /MaxListenersExceededWarning/);
      assert.deepStrictEqual({ ...counts }, { 'c1:1': 1, 'c2:2': 1, 'ctrue:4': 1, 'scale:4': 1 });
    });

    it('rejects invalid counts', async () => {
      const { stdout, summary } = await runTest('validation.js', [], { isolation });
      assert.match(stdout, /^ok \d+ - t\.test\(\) and global test\(\) reject invalid counts/m);
      assert.match(stdout, /^ok \d+ - undefined uses the default/m);
      assert.match(stdout, /^ok \d+ - a rejected subtest counts toward the plan, as without repeat/m);
      assert.match(stdout, /not ok \d+ - wrapper/);
      assert.match(stdout, /not ok \d+ - suite with invalid child/);
      assert.strictEqual(summary.fail, 0);
      assert.strictEqual(summary.suites, 2);
    });

    it('adds repetition metadata to execution events', async () => {
      const { events } = await collectEvents('events.js', isolation, 'absent');
      const byType = (type, name) => events.filter((e) => e.type === type && e.name === name);
      for (const type of ['test:enqueue', 'test:dequeue', 'test:start', 'test:complete', 'test:pass']) {
        const leaves = byType(type, 'leaf');
        assert.strictEqual(leaves.length, 3, type);
        const groupId = leaves.find((e) => e.repetition.index === 0).testId;
        assert.deepStrictEqual(
          leaves.map((e) => e.repetition).sort((a, b) => a.index - b.index),
          [0, 1, 2].map((index) => ({ groupId, index, count: 3 })),
        );
        assert.strictEqual(new Set(leaves.map((e) => e.testId)).size, 3);
        for (const name of ['single', 'outer', 'child']) {
          for (const e of byType(type, name)) {
            assert.strictEqual(e.hasRepetition, false, `${type} ${name}`);
          }
        }
      }
      const logs = byType('test:log', 'leaf');
      assert.strictEqual(logs.length, 3);
      assert.ok(logs.every((e) => e.repetition.count === 3));

      const parents = byType('test:pass', 'parent');
      const children = byType('test:pass', 'child');
      assert.strictEqual(parents.length, 2);
      assert.deepStrictEqual(
        children.map((e) => e.parentId).sort(),
        parents.map((e) => e.testId).sort(),
      );
      const { counts } = events.find((e) => e.type === 'test:summary' && e.counts.tests > 0);
      assert.strictEqual(counts.tests, 8);
      assert.strictEqual(counts.passed, 8);
    });
  });
}

describe('repeat with runner modes', () => {
  it('applies cancellation to its existing scope', async () => {
    const { code, counts, stdout } = await runTest('cancellation.js');
    assert.strictEqual(code, 1);
    assert.strictEqual(counts['pre-aborted'], undefined);
    assert.strictEqual(counts['timeout-body'], 3);
    // The parent timeout prevents queued executions from starting.
    assert.strictEqual(counts.hangs, 1);
    assert.strictEqual(counts['abort-child'], 3);
    assert.strictEqual(stdout.match(/not ok \d+ - pre-aborted \[\d\/3\]/g).length, 3);
    assert.match(stdout, /not ok \d+ - one execution times out \[1\/3\]/);
    assert.match(stdout, /^ok \d+ - one execution times out \[2\/3\]/m);
    assert.match(stdout, /^ok \d+ - one execution times out \[3\/3\]/m);
    assert.strictEqual(stdout.match(/not ok \d+ - hangs \[\d\/3\]/g).length, 3);
  });

  it('filters by the original test names', async () => {
    let result = await runTest('selection.js', ['--test-name-pattern=^repeated$']);
    assert.deepStrictEqual({ ...result.counts }, { repeated: 3 });
    result = await runTest('selection.js', ['--test-name-pattern=\\[1/3\\]']);
    assert.deepStrictEqual({ ...result.counts }, {});
    result = await runTest('selection.js', ['--test-skip-pattern=other']);
    assert.strictEqual(result.counts.other, undefined);
    assert.strictEqual(result.counts.repeated, 3);
    result = await runTest('selection.js', ['--test-only']);
    assert.deepStrictEqual({ ...result.counts }, { 'only-target': 2 });
  });

  it('reproduces scheduling decisions with the same seed', async () => {
    const order = async () => {
      const { code, stdout } = await runTest('order.js', ['--test-random-seed=1234']);
      return { code, log: readFileSync(tmpdir.resolve(`log-${logCount - 1}.txt`), 'utf8'), stdout };
    };
    const first = await order();
    const second = await order();
    assert.strictEqual(first.code, 0);
    assert.strictEqual(first.log, second.log);
  });

  it('keeps instrumentation per execution', async () => {
    const { counts, stdout } = await runTest('instrumentation.js');
    // Five executions, plus the root test's existing span.
    assert.strictEqual(counts.end, 6);
    assert.deepStrictEqual(
      Object.keys(counts).filter((k) => k.startsWith('store:')).sort(),
      ['store:1', 'store:2', 'store:3'],
    );
    assert.match(stdout, /Test "late error \[1\/2\]" at .* generated asynchronous activity after the test ended/);
    assert.match(stdout, /Test "late error \[2\/2\]" at .* generated asynchronous activity after the test ended/);
  });
});

describe('repeat reporters', () => {
  it('suffixes repeated executions in spec, tap, junit, and tree output', async () => {
    const spec = await runTest('events.js', [], { reporter: 'spec' });
    assert.match(spec.stdout, /✔ leaf \[1\/3\]/);
    assert.match(spec.stdout, /✔ leaf \[3\/3\]/);
    assert.match(spec.stdout, /▶ parent \[2\/2\]\n {2}✔ child/);
    assert.match(spec.stdout, /✔ single \(/);

    const tap = await runTest('events.js', [], { reporter: 'tap' });
    assert.match(tap.stdout, /# Subtest: leaf \[2\/3\]\n {4}ok 2 - leaf \[2\/3\]/);
    assert.match(tap.stdout, /ok \d+ - single\n/);

    const junit = await runTest('events.js', [], { reporter: 'junit' });
    for (let i = 1; i <= 3; i++) {
      assert.match(junit.stdout, new RegExp(`<testcase name="leaf \\[${i}/3\\]"[^>]* classname="outer"`));
    }
    assert.match(junit.stdout, /<testsuite name="parent \[1\/2\]"/);
    // The class name tells apart the subtests of each execution.
    for (let i = 1; i <= 2; i++) {
      assert.match(junit.stdout, new RegExp(`<testcase name="child"[^>]* classname="parent \\[${i}/2\\]"`));
    }

    const tree = await runTest('events.js', [], { reporter: 'tree' });
    assert.match(tree.stdout, /✔ leaf \[3\/3\] \(/);
    assert.match(tree.stdout, /▶ parent \[2\/2\]\n\s*✔ child/);

    const dot = await runTest('events.js', [], { reporter: 'dot' });
    assert.match(dot.stdout, /^\.{9}\n/);
  });

  it('keeps output unchanged without repetition', async () => {
    const { stdout } = await runTest('root.js', ['--experimental-test-repeat=1'], { reporter: 'tap' });
    assert.doesNotMatch(stdout, /\[\d+\/\d+\]/);
  });
});

describe('repeat outside test bodies', () => {
  it('does not apply the root count to tests created by hooks', async () => {
    const { counts } = await runTest('hook-test.js', ['--experimental-test-repeat=3'],
                                     { isolation: 'none' });
    // One test per hook execution, each executed once.
    assert.deepStrictEqual({ ...counts }, { 'leaf': 3, 'from-hook': 3 });
  });

  it('labels interrupted executions', { skip: common.isWindows && 'signals are not supported' }, async () => {
    for (const [reporter, expected] of [
      ['tap', /# Interrupted while running: hangs \[1\/2\]/],
      ['spec', /Interrupted while running:\n\n⚠ hangs \[1\/2\] \(/],
      ['tree', /Interrupted while running:\n.*\n {2}- hangs \[1\/2\] \([\s\S]*Failed tests:[\s\S]*- hangs \[2\/2\] \(/],
    ]) {
      const child = spawn(process.execPath, [
        '--test', '--test-isolation=none', `--test-reporter=${reporter}`, fixture('interrupted.js'),
      ], { env: { ...process.env, NO_COLOR: '1' } });
      let stdout = '';
      child.stdout.setEncoding('utf8');
      child.stdout.on('data', (chunk) => { stdout += chunk; });
      child.stderr.setEncoding('utf8');
      child.stderr.on('data', (chunk) => {
        if (chunk.includes('started')) child.kill('SIGINT');
      });
      const [code] = await once(child, 'exit');
      assert.strictEqual(code, 1, reporter);
      assert.match(stdout, expected, reporter);
    }
  });
});

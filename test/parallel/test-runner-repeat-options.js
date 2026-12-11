'use strict';
// Checks the run-wide repeat count, set by --experimental-test-repeat or
// run({ repeat }): validation, forwarding to child processes, the snapshot
// update restriction, and the experimental warning.
const common = require('../common');
const tmpdir = require('../common/tmpdir');
const fixtures = require('../common/fixtures');
const assert = require('node:assert');
const { readFileSync, existsSync, writeFileSync } = require('node:fs');
const { describe, it } = require('node:test');

tmpdir.refresh();
let logCount = 0;

function fixture(name) {
  return fixtures.path('test-runner', 'repeat', name);
}

// Runs node and returns its result, plus the lines the fixtures logged.
async function runWithLog(args, env = {}) {
  const log = tmpdir.resolve(`log-${logCount++}.txt`);
  const result = await common.spawnPromisified(process.execPath, args, {
    env: { ...process.env, REPEAT_LOG: log, ...env },
  });
  const lines = existsSync(log) ? readFileSync(log, 'utf8').trim().split('\n') : [];
  return { ...result, lines };
}

describe('--experimental-test-repeat', () => {
  it('rejects malformed values', async () => {
    for (const [value, message] of [
      ['-1', /invalid value for --experimental-test-repeat/],
      ['1.5', /invalid value for --experimental-test-repeat/],
      ['abc', /invalid value for --experimental-test-repeat/],
      ['', /--experimental-test-repeat= requires an argument/],
    ]) {
      const { code, stderr, lines } = await runWithLog(['--test', `--experimental-test-repeat=${value}`, fixture('root.js')]);
      assert.strictEqual(code, 9, value);
      assert.match(stderr, message);
      assert.deepStrictEqual(lines, []);
    }
  });

  it('rejects out of range values', async () => {
    for (const value of ['0', '4294967296']) {
      for (const args of [['--test', fixture('root.js')], [fixture('root.js')]]) {
        const { code, stderr, lines } = await runWithLog([`--experimental-test-repeat=${value}`, ...args]);
        assert.strictEqual(code, 1, value);
        assert.match(stderr, new RegExp(
          `The value of "--experimental-test-repeat" is out of range\\. It must be >= 1 && <= 4294967295\\. Received ${value}`));
        assert.deepStrictEqual(lines, []);
      }
    }
  });

  it('accepts counts up to 4294967295', async () => {
    const { code, stderr } = await runWithLog(['--experimental-test-repeat=4294967295', fixture('empty.js')]);
    assert.strictEqual(code, 0, stderr);
  });

  it('is not allowed in NODE_OPTIONS', { skip: process.config.variables.node_without_node_options }, async () => {
    const { code, stderr } = await runWithLog([fixture('root.js')], { NODE_OPTIONS: '--experimental-test-repeat=2' });
    assert.strictEqual(code, 9);
    assert.match(stderr, /--experimental-test-repeat=? is not allowed in NODE_OPTIONS/);
  });

  it('repeats tests when running a file directly', async () => {
    const { code, lines } = await runWithLog(['--experimental-test-repeat=2', fixture('root.js')]);
    assert.strictEqual(code, 0);
    assert.deepStrictEqual(lines, ['root-default', 'root-default']);
  });

  it('can be set in a configuration file', async () => {
    const config = tmpdir.resolve('repeat-config.json');
    writeFileSync(config, JSON.stringify({ test: { 'experimental-test-repeat': 3 } }));
    const { code, lines, stderr } = await runWithLog([`--config-file=${config}`, '--test', fixture('root.js')]);
    assert.strictEqual(code, 0, stderr);
    assert.strictEqual(lines.length, 3);
  });

  it('forwards one resolved value to child processes', async () => {
    const run = (execArgs, repeat, extra) => runWithLog([
      ...execArgs, fixture('collect-events.mjs'), fixture('argv.js'), 'process', String(repeat),
      JSON.stringify(extra ?? {}),
    ]);
    const flag = '--experimental-test-repeat';
    assert.deepStrictEqual((await run([], 'absent')).lines, ['none']);
    assert.deepStrictEqual((await run([`${flag}=3`], 1)).lines, ['none']);
    assert.deepStrictEqual((await run([`${flag}=3`], 'absent')).lines,
                           [`${flag}=3`, `${flag}=3`, `${flag}=3`]);
    // An explicit execArgv value is appended last and takes precedence.
    const { lines } = await run([`${flag}=3`], 'absent', { execArgv: [`${flag}=2`] });
    assert.strictEqual(lines.length, 2);
  });

  it('cannot be greater than 1 with --test-update-snapshots', async () => {
    const message = /either --experimental-test-repeat or --test-update-snapshots can be used, not both/;
    let result = await runWithLog(['--test', '--test-update-snapshots', '--experimental-test-repeat=2',
                                   fixture('root.js')]);
    assert.strictEqual(result.code, 9);
    assert.match(result.stderr, message);
    assert.deepStrictEqual(result.lines, []);

    // A count of 1 does not repeat anything.
    result = await runWithLog(['--test', '--test-update-snapshots', '--experimental-test-repeat=1',
                               fixture('root.js')]);
    assert.strictEqual(result.code, 0, result.stderr);
    assert.deepStrictEqual(result.lines, ['root-default']);

    // The CLI conflict is rejected even if run() would request 1.
    result = await runWithLog(['--test-update-snapshots', '--experimental-test-repeat=2',
                               fixture('collect-events.mjs'), fixture('root.js'), 'process', '1']);
    assert.strictEqual(result.code, 9);
    assert.match(result.stderr, message);
  });
});

describe('run({ repeat })', () => {
  it('validates the option', async () => {
    const script = `
      const assert = require('node:assert');
      const { run } = require('node:test');
      for (const repeat of [0, -1, 1.5, NaN, Infinity, '2', true, null]) {
        assert.throws(() => run({ files: [], repeat }),
                      { code: /ERR_INVALID_ARG_TYPE|ERR_OUT_OF_RANGE/ }, String(repeat));
      }
      assert.throws(() => run({ files: [], repeat: 2 ** 32 }), { code: 'ERR_OUT_OF_RANGE' });
      run({ files: [], repeat: 2 ** 32 - 1 });
    `;
    const { code, stderr } = await runWithLog(['-e', script]);
    assert.strictEqual(code, 0, stderr);
  });

  it('cannot be greater than 1 when updating snapshots', async () => {
    const result = await runWithLog(['--test-update-snapshots', fixture('collect-events.mjs'),
                                     fixture('root.js'), 'process', '2']);
    assert.notStrictEqual(result.code, 0);
    assert.match(result.stderr,
                 /The property 'options\.repeat' is not supported when updating snapshots/);
    assert.deepStrictEqual(result.lines, []);

    // A count of 1, or leaving the option out, remains allowed.
    for (const value of ['1', 'absent']) {
      const allowed = await runWithLog(['--test-update-snapshots', fixture('collect-events.mjs'),
                                        fixture('root.js'), 'process', value]);
      assert.strictEqual(allowed.code, 0, value);
      assert.deepStrictEqual(allowed.lines, ['root-default'], value);
    }
  });

  it('reports a child option conflict as a file failure', async () => {
    const { code, stdout, lines } = await runWithLog([
      fixture('collect-events.mjs'), fixture('root.js'), 'process', '2',
      JSON.stringify({ execArgv: ['--test-update-snapshots'] }),
    ]);
    assert.strictEqual(code, 0);
    const events = JSON.parse(stdout);
    assert.ok(events.some((e) => e.type === 'test:fail' && e.name.endsWith('root.js')));
    assert.deepStrictEqual(lines, []);
  });
});

describe('experimental warning', () => {
  const warning = 'ExperimentalWarning: Test repetition is an experimental feature';
  const count = (stderr) => stderr.split(warning).length - 1;

  it('is emitted once per process for the command-line flag', async () => {
    for (const isolation of ['process', 'none']) {
      const { code, stderr, stdout } = await runWithLog([
        '--test', `--test-isolation=${isolation}`, '--test-reporter=tap',
        '--experimental-test-repeat=2', fixture('root.js'),
      ]);
      assert.strictEqual(code, 0);
      assert.strictEqual(count(stderr), 1, isolation);
      // Like other experimental flags, a child process that receives the
      // forwarded flag warns too, and the reporter shows its stderr.
      assert.strictEqual(count(stdout), isolation === 'process' ? 1 : 0, isolation);
    }
  });

  it('is emitted for an explicit count of 1', async () => {
    const { code, stderr } = await runWithLog([
      '--test', '--test-isolation=none', '--experimental-test-repeat=1', fixture('root.js'),
    ]);
    assert.strictEqual(code, 0);
    assert.strictEqual(count(stderr), 1);
  });

  it('is emitted once for run() and test options', async () => {
    let result = await runWithLog([fixture('collect-events.mjs'), fixture('root.js'), 'none', '2']);
    assert.strictEqual(count(result.stderr), 1);
    result = await runWithLog([fixture('precedence.js')]);
    assert.strictEqual(result.code, 0);
    assert.strictEqual(count(result.stderr), 1);
  });

  it('is not emitted without repetition', async () => {
    const { code, stderr } = await runWithLog(['--test', '--test-isolation=none', fixture('root.js')]);
    assert.strictEqual(code, 0);
    assert.strictEqual(count(stderr), 0);
  });
});

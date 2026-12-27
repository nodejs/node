import * as common from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import tmpdir from '../common/tmpdir.js';
import assert from 'node:assert';
import { spawn } from 'node:child_process';
import { readFileSync, writeFileSync } from 'node:fs';
import { availableParallelism } from 'node:os';
import { text } from 'node:stream/consumers';
import { describe, it, run } from 'node:test';

const fixture = (name) => fixtures.path('test-runner', 'config-event', name);
const fileA = fixture('a.test.js');
const fileB = fixture('b.test.js');
const reporterFlag = `--test-reporter=${fixtures.fileURL('test-runner', 'config-event', 'reporter.mjs')}`;
const defaultConcurrency = Math.max(availableParallelism() - 1, 1);
const kTestNames = ['first', 'second', 'third', 'fourth', 'nested'];

tmpdir.refresh();

const defaults = {
  watch: false,
  only: false,
  repeat: 1,
  concurrency: 1,
  coverage: false,
};

async function spawnAndCollect(args) {
  const env = { ...process.env, NODE_NO_WARNINGS: '1' };
  // The spawned process must not behave as a child of a test runner.
  delete env.NODE_TEST_CONTEXT;
  const child = spawn(process.execPath, args, { env });
  const [stdout, stderr] = await Promise.all([text(child.stdout), text(child.stderr)]);

  assert.strictEqual(stderr, '');
  const { types, configs, passed } = JSON.parse(stdout);

  // Regardless of the mode, there is a single event, preceding all others.
  assert.strictEqual(configs.length, 1);
  assert.strictEqual(types[0], 'test:config');
  return {
    config: configs[0],
    // Exclude the tests representing files.
    passed: passed.filter((name) => kTestNames.includes(name)),
  };
}

// Each of these returns the reported configuration and the tests that passed.
const modes = {
  cli: (flags = [], files = [fileA]) =>
    spawnAndCollect(['--test', reporterFlag, ...flags, ...files]),
  file: (flags = [], [file] = [fileA]) =>
    spawnAndCollect([reporterFlag, ...flags, file]),
  // `options` is the source of an object literal, without its curly brackets.
  run: (options = '', flags = [], files = [fileA]) =>
    spawnAndCollect([...flags, fixture('run.js'), `{ files: ${JSON.stringify(files)}, ${options} }`]),
};

function assertFilters({ config, passed }, expectedFilters, expectedPassed) {
  const { testNamePatterns, testSkipPatterns, testTagFilters } = config;
  assert.deepStrictEqual(
    { testNamePatterns, testSkipPatterns, testTagFilters },
    { testNamePatterns: undefined, testSkipPatterns: undefined, testTagFilters: undefined, ...expectedFilters },
  );
  assert.deepStrictEqual(passed, expectedPassed);
}

describe('test:config event', { concurrency: !process.env.TEST_PARALLEL }, () => {
  describe('defaults', () => {
    it('should report --test', async () => {
      const { config } = await modes.cli();
      assert.deepStrictEqual(config, {
        ...defaults, mode: 'cli', isolation: 'process', concurrency: defaultConcurrency,
      });
    });

    it('should report --test without isolation', async () => {
      const { config } = await modes.cli(['--test-isolation=none']);
      assert.deepStrictEqual(config, { ...defaults, mode: 'cli', isolation: 'none' });
    });

    it('should report run()', async () => {
      const { config } = await modes.run();
      assert.deepStrictEqual(config, { ...defaults, mode: 'run', isolation: 'process' });
    });

    it('should report run() without isolation', async () => {
      const { config } = await modes.run('isolation: "none"');
      assert.deepStrictEqual(config, { ...defaults, mode: 'run', isolation: 'none' });
    });

    it('should report a directly executed file', async () => {
      const { config } = await modes.file();
      assert.deepStrictEqual(config, { ...defaults, mode: 'file' });
    });
  });

  // Every entry is verified using the command line, both with and without
  // `--test`, and using run(). `passed` verifies that the reported values are
  // the ones in effect.
  const filters = [
    {
      name: 'a single name pattern',
      flags: ['--test-name-pattern=first'],
      options: 'testNamePatterns: "first"',
      expected: { testNamePatterns: ['/first/'] },
      passed: ['first'],
    },
    {
      name: 'multiple name patterns',
      flags: ['--test-name-pattern=first', '--test-name-pattern=/SECOND/i'],
      options: 'testNamePatterns: ["first", /SECOND/i]',
      expected: { testNamePatterns: ['/first/', '/SECOND/i'] },
      passed: ['first', 'second'],
    },
    {
      name: 'a single skip pattern',
      flags: ['--test-skip-pattern=/FIRST/i'],
      options: 'testSkipPatterns: /FIRST/i',
      expected: { testSkipPatterns: ['/FIRST/i'] },
      passed: ['second', 'third'],
    },
    {
      name: 'multiple skip patterns',
      flags: ['--test-skip-pattern=first', '--test-skip-pattern=second'],
      options: 'testSkipPatterns: ["first", "/second/"]',
      expected: { testSkipPatterns: ['/first/', '/second/'] },
      passed: ['third'],
    },
    {
      name: 'a single tag filter',
      flags: ['--experimental-test-tag-filter=first || missing'],
      options: 'testTagFilters: "first || missing"',
      expected: { testTagFilters: ['first || missing'] },
      passed: ['first'],
    },
    {
      name: 'multiple tag filters',
      flags: ['--experimental-test-tag-filter=shared', '--experimental-test-tag-filter=!first'],
      options: 'testTagFilters: ["shared", "!first"]',
      expected: { testTagFilters: ['shared', '!first'] },
      passed: ['second'],
    },
    {
      name: 'filters of different types',
      flags: ['--test-name-pattern=s', '--test-skip-pattern=second', '--experimental-test-tag-filter=shared'],
      options: 'testNamePatterns: "s", testSkipPatterns: "second", testTagFilters: "shared"',
      expected: { testNamePatterns: ['/s/'], testSkipPatterns: ['/second/'], testTagFilters: ['shared'] },
      passed: ['first'],
    },
    {
      name: 'filters that match no tests',
      flags: ['--experimental-test-tag-filter=missing'],
      options: 'testTagFilters: "missing"',
      expected: { testTagFilters: ['missing'] },
      passed: [],
    },
  ];

  describe('filters', () => {
    for (const { name, flags, options, expected, passed } of filters) {
      for (const isolation of ['process', 'none']) {
        it(`should report ${name} using --test (isolation: ${isolation})`, async () => {
          assertFilters(await modes.cli([`--test-isolation=${isolation}`, ...flags]), expected, passed);
        });

        it(`should report ${name} using run() (isolation: ${isolation})`, async () => {
          assertFilters(await modes.run(`isolation: "${isolation}", ${options}`), expected, passed);
        });
      }

      it(`should report ${name} using a directly executed file`, async () => {
        assertFilters(await modes.file(flags), expected, passed);
      });
    }

    it('should not report empty lists', async () => {
      const { config, passed } = await modes.run('testNamePatterns: [], testSkipPatterns: [], testTagFilters: []');
      assert.deepStrictEqual(config, { ...defaults, mode: 'run', isolation: 'process' });
      assert.deepStrictEqual(passed, ['first', 'second', 'third']);
    });
  });

  const values = [
    { flags: ['--test-only'], options: 'only: true', expected: { only: true } },
    { flags: ['--experimental-test-repeat=2'], options: 'repeat: 2', expected: { repeat: 2 } },
    { flags: ['--test-timeout=54321'], options: 'timeout: 54321', expected: { timeout: 54321 } },
    { flags: ['--test-random-seed=0'], options: 'randomSeed: 0', expected: { randomSeed: 0 } },
    { flags: ['--test-random-seed=123'], options: 'randomSeed: 123', expected: { randomSeed: 123 } },
  ];

  describe('values', () => {
    for (const { flags, options, expected } of values) {
      for (const isolation of ['process', 'none']) {
        it(`should report ${flags} using --test (isolation: ${isolation})`, async () => {
          const { config } = await modes.cli([`--test-isolation=${isolation}`, ...flags]);
          assert.deepStrictEqual(config, {
            ...defaults,
            mode: 'cli',
            isolation,
            concurrency: isolation === 'none' ? 1 : defaultConcurrency,
            ...expected,
          });
        });

        it(`should report { ${options} } using run() (isolation: ${isolation})`, async () => {
          const { config } = await modes.run(`isolation: "${isolation}", ${options}`);
          assert.deepStrictEqual(config, { ...defaults, mode: 'run', isolation, ...expected });
        });
      }

      it(`should report ${flags} using a directly executed file`, async () => {
        const { config } = await modes.file(flags);
        assert.deepStrictEqual(config, { ...defaults, mode: 'file', ...expected });
      });
    }

    it('should not report an infinite timeout', async () => {
      const { config } = await modes.run('timeout: Infinity');
      assert.deepStrictEqual(config, { ...defaults, mode: 'run', isolation: 'process' });
    });

    it('should report the generated random seed', async () => {
      const results = await Promise.all([modes.cli(['--test-randomize']), modes.run('randomize: true')]);
      for (const { config } of results) {
        assert(Number.isInteger(config.randomSeed));
      }
    });

    it('should report the seed used by a randomized directly executed file', async () => {
      const randomized = await modes.file(['--test-randomize']);
      const { randomSeed } = randomized.config;
      const seeded = await modes.file([`--test-random-seed=${randomSeed}`]);
      assert.deepStrictEqual(randomized, seeded);
    });
  });

  describe('concurrency', () => {
    for (const [value, expected] of [
      ['true', defaultConcurrency], ['false', 1], ['3', 3], ['undefined', 1],
    ]) {
      it(`should report the resolved value of ${value} using run()`, async () => {
        const { config } = await modes.run(`concurrency: ${value}`);
        assert.strictEqual(config.concurrency, expected);
      });
    }

    it('should report --test-concurrency', async () => {
      const { config } = await modes.cli(['--test-concurrency=3']);
      assert.strictEqual(config.concurrency, 3);
    });

    it('should ignore --test-concurrency without isolation', async () => {
      const { config } = await modes.cli(['--test-isolation=none', '--test-concurrency=3']);
      assert.strictEqual(config.concurrency, 1);
    });
  });

  describe('shard', () => {
    const shard = { index: 2, total: 2 };

    it('should report --test-shard', async () => {
      const { config, passed } = await modes.cli(['--test-shard=2/2'], [fileA, fileB]);
      assert.deepStrictEqual(config.shard, shard);
      assert.deepStrictEqual(passed, ['fourth']);
    });

    it('should report the shard option of run()', async () => {
      const { config, passed } = await modes.run('shard: { index: 2, total: 2 }', [], [fileA, fileB]);
      assert.deepStrictEqual(config.shard, shard);
      assert.deepStrictEqual(passed, ['fourth']);
    });

    it('should not report a shard for a directly executed file', async () => {
      const { config, passed } = await modes.file(['--test-shard=2/2']);
      assert.strictEqual(config.shard, undefined);
      assert.deepStrictEqual(passed, ['first', 'second', 'third']);
    });
  });

  describe('coverage', { skip: !process.features.inspector && 'inspector is disabled' }, () => {
    const pickCoverage = ({ config }) => Object.fromEntries(
      Object.entries(config).filter(([key]) => /coverage/i.test(key)),
    );
    const enabled = {
      coverage: true,
      coverageIncludeAll: false,
      lineCoverage: 0,
      branchCoverage: 0,
      functionCoverage: 0,
    };

    it('should report the defaults', async () => {
      const results = await Promise.all([
        modes.cli(['--experimental-test-coverage']),
        modes.file(['--experimental-test-coverage']),
        modes.run('coverage: true'),
      ]);
      for (const result of results) {
        const { coverageExcludeGlobs, ...rest } = pickCoverage(result);
        assert.deepStrictEqual(rest, enabled);
        assert.strictEqual(coverageExcludeGlobs.length, 1);
      }
    });

    it('should report single values', async () => {
      const flags = [
        '--experimental-test-coverage',
        '--test-coverage-include=**/a.*',
        '--test-coverage-exclude=**/b.*',
      ];
      const expected = {
        ...enabled,
        coverageIncludeGlobs: ['**/a.*'],
        coverageExcludeGlobs: ['**/b.*'],
      };
      const results = await Promise.all([
        modes.cli(flags),
        modes.file(flags),
        modes.run('coverage: true, coverageIncludeGlobs: "**/a.*", coverageExcludeGlobs: "**/b.*"'),
      ]);
      for (const result of results) {
        assert.deepStrictEqual(pickCoverage(result), expected);
      }
    });

    it('should report multiple values', async () => {
      const flags = [
        '--experimental-test-coverage',
        '--test-coverage-include=**/a.*',
        '--test-coverage-include=**/b.*',
        '--test-coverage-exclude=**/c.*',
        '--test-coverage-exclude=**/d.*',
        '--test-coverage-include-all',
        '--test-coverage-lines=1',
        '--test-coverage-branches=2',
        '--test-coverage-functions=3',
      ];
      const expected = {
        coverage: true,
        coverageIncludeAll: true,
        coverageIncludeGlobs: ['**/a.*', '**/b.*'],
        coverageExcludeGlobs: ['**/c.*', '**/d.*'],
        lineCoverage: 1,
        branchCoverage: 2,
        functionCoverage: 3,
      };
      const results = await Promise.all([
        modes.cli(flags),
        modes.file(flags),
        modes.run(JSON.stringify(expected).slice(1, -1)),
      ]);
      for (const result of results) {
        assert.deepStrictEqual(pickCoverage(result), expected);
      }
    });
  });

  describe('sources', () => {
    it('should report values from a configuration file', async () => {
      const configFile = tmpdir.resolve('node.config.json');
      writeFileSync(configFile, JSON.stringify({
        test: {
          'experimental-test-tag-filter': ['shared', '!first'],
          'test-name-pattern': ['s'],
          'test-timeout': 54321,
        },
      }));
      const { config, passed } = await modes.cli([`--experimental-config-file=${configFile}`]);
      assert.deepStrictEqual(config.testTagFilters, ['shared', '!first']);
      assert.deepStrictEqual(config.testNamePatterns, ['/s/']);
      assert.strictEqual(config.timeout, 54321);
      assert.deepStrictEqual(passed, ['second']);
    });

    for (const isolation of ['process', 'none']) {
      it(`should not report tag filter flags ignored by run() (isolation: ${isolation})`, async () => {
        const { config, passed } = await modes.run(
          `isolation: "${isolation}"`, ['--experimental-test-tag-filter=first']);
        assert.strictEqual(config.testTagFilters, undefined);
        assert.deepStrictEqual(passed, ['first', 'second', 'third']);
      });

      it(`should report the tag filters of run() over the flags (isolation: ${isolation})`, async () => {
        const { config, passed } = await modes.run(
          `isolation: "${isolation}", testTagFilters: "second"`, ['--experimental-test-tag-filter=first']);
        assert.deepStrictEqual(config.testTagFilters, ['second']);
        assert.deepStrictEqual(passed, ['second']);
      });

      it(`should report the skip patterns run() inherits from the flags (isolation: ${isolation})`, async () => {
        const { config, passed } = await modes.run(
          `isolation: "${isolation}"`, ['--test-skip-pattern=first']);
        assert.deepStrictEqual(config.testSkipPatterns, ['/first/']);
        assert.deepStrictEqual(passed, ['second', 'third']);
      });
    }

    it('should report the skip patterns of run() in addition to the flags with isolation', async () => {
      const { config, passed } = await modes.run('testSkipPatterns: "second"', ['--test-skip-pattern=first']);
      assert.deepStrictEqual(config.testSkipPatterns, ['/first/', '/second/']);
      assert.deepStrictEqual(passed, ['third']);
    });

    it('should report the skip patterns of run() instead of the flags without isolation', async () => {
      const { config, passed } = await modes.run(
        'isolation: "none", testSkipPatterns: "second"', ['--test-skip-pattern=first']);
      assert.deepStrictEqual(config.testSkipPatterns, ['/second/']);
      assert.deepStrictEqual(passed, ['first', 'third']);
    });
  });

  describe('delivery', () => {
    for (const isolation of ['process', 'none']) {
      it(`should be emitted once for multiple files (isolation: ${isolation})`, async () => {
        const results = await Promise.all([
          modes.cli([`--test-isolation=${isolation}`], [fileA, fileB]),
          modes.run(`isolation: "${isolation}"`, [], [fileA, fileB]),
        ]);
        for (const { passed } of results) {
          assert.deepStrictEqual(passed, ['first', 'second', 'third', 'fourth']);
        }
      });
    }

    it('should be received by listeners added after calling run()', async () => {
      const stream = run({ files: [fileB] });
      stream.on('test:config', common.mustCall((data) => {
        assert.strictEqual(data.mode, 'run');
      }));
      await stream.toArray();
    });

    it('should be emitted after the setup function of run()', async () => {
      const setup = common.mustCall((stream) => {
        stream.on('test:config', common.mustCall());
      });
      await run({ files: [fileB], setup }).toArray();
    });

    it('should be emitted when there are no files', async () => {
      const [first] = await run({ files: [] }).toArray();
      assert.strictEqual(first.type, 'test:config');
    });

    it('should be received by all reporters', async () => {
      const destination = tmpdir.resolve('report.json');
      const { config } = await spawnAndCollect([
        '--test',
        reporterFlag, '--test-reporter-destination=stdout',
        reporterFlag, `--test-reporter-destination=${destination}`,
        fileA,
      ]);
      const other = JSON.parse(readFileSync(destination, 'utf8'));
      assert.deepStrictEqual(other.configs, [config]);
    });

    it('should report the mode of run() called by a test file', async () => {
      const { config, passed } = await modes.cli(['--test-isolation=none'], [fixture('nested-run.js')]);
      assert.strictEqual(config.mode, 'cli');
      assert.deepStrictEqual(passed, ['nested']);
    });
  });
});

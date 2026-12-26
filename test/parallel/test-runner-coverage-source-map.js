'use strict';
const common = require('../common');
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const { pathToFileURL } = require('url');
const fixtures = require('../common/fixtures');
const tmpdir = require('../common/tmpdir');
common.skipIfInspectorDisabled();

const { describe, it } = require('node:test');

function generateReport(report) {
  report = ([
    '# start of coverage report',
    ...report,
    '# end of coverage report',
  ]).join('\n');
  if (common.isWindows) {
    report = report.replaceAll('/', '\\');
  }
  return report;
}

const flags = [
  '--enable-source-maps',
  '--test',
  '--experimental-test-coverage',
  '--test-coverage-exclude=!test/**',
  '--test-reporter',
  'tap',
  '--no-experimental-strip-types',
];

describe('Coverage with source maps', async () => {
  await it('should work with source maps', async (t) => {
    const report = generateReport([
      '# --------------------------------------------------------------',
      '# file          | line % | branch % | funcs % | uncovered lines',
      '# --------------------------------------------------------------',
      '# a.test.ts     |  53.85 |   100.00 |  100.00 | 8-13',  // part of a bundle
      '# b.test.ts     |  55.56 |   100.00 |  100.00 | 1 7-9', // part of a bundle
      '# index.test.js |  71.43 |    66.67 |  100.00 | 6-7',  // no source map
      '# stdin.test.ts |  57.14 |   100.00 |  100.00 | 4-6',  // Source map without original file
      '# --------------------------------------------------------------',
      '# all files     |  58.33 |    87.50 |  100.00 | ',
      '# --------------------------------------------------------------',
    ]);

    const spawned = await common.spawnPromisified(process.execPath, flags, {
      cwd: fixtures.path('test-runner', 'coverage')
    });

    t.assert.strictEqual(spawned.stderr, '');
    t.assert.ok(spawned.stdout.includes(report));
    t.assert.strictEqual(spawned.code, 1);
  });

  await it('should only work with --enable-source-maps', async (t) => {
    const report = generateReport([
      '# --------------------------------------------------------------',
      '# file          | line % | branch % | funcs % | uncovered lines',
      '# --------------------------------------------------------------',
      '# a.test.mjs    | 100.00 |   100.00 |  100.00 | ',
      '# index.test.js |  71.43 |    66.67 |  100.00 | 6-7',
      '# stdin.test.js | 100.00 |   100.00 |  100.00 | ',
      '# --------------------------------------------------------------',
      '# all files     |  85.71 |    87.50 |  100.00 | ',
      '# --------------------------------------------------------------',
    ]);

    const spawned = await common.spawnPromisified(process.execPath, flags.slice(1), {
      cwd: fixtures.path('test-runner', 'coverage')
    });
    t.assert.strictEqual(spawned.stderr, '');
    t.assert.ok(spawned.stdout.includes(report));
    t.assert.strictEqual(spawned.code, 1);
  });

  await it('should ignore erased TypeScript import type lines', async (t) => {
    const report = generateReport([
      '# ----------------------------------------------------------',
      '# file      | line % | branch % | funcs % | uncovered lines',
      '# ----------------------------------------------------------',
      '# src       |        |          |         | ',
      '#  a.mts    | 100.00 |   100.00 |  100.00 | ',
      '# test.mjs  | 100.00 |   100.00 |  100.00 | ',
      '# ----------------------------------------------------------',
      '# all files | 100.00 |   100.00 |  100.00 | ',
      '# ----------------------------------------------------------',
    ]);

    const spawned = await common.spawnPromisified(process.execPath, [
      ...flags,
      'test.mjs',
    ], {
      cwd: fixtures.path('test-runner', 'source-maps', 'type-only-import'),
    });

    t.assert.strictEqual(spawned.stderr, '');
    t.assert.ok(spawned.stdout.includes(report));
    t.assert.strictEqual(spawned.code, 0);
  });

  await it('properly accounts for line endings in source maps', async (t) => {
    const report = generateReport([
      '# ------------------------------------------------------------------',
      '# file              | line % | branch % | funcs % | uncovered lines',
      '# ------------------------------------------------------------------',
      '# test              |        |          |         | ',
      '#  fixtures         |        |          |         | ',
      '#   test-runner     |        |          |         | ',
      '#    source-maps    |        |          |         | ',
      '#     line-lengths  |        |          |         | ',
      '#      index.ts     | 100.00 |   100.00 |  100.00 | ',
      '# ------------------------------------------------------------------',
      '# all files         | 100.00 |   100.00 |  100.00 | ',
      '# ------------------------------------------------------------------',
    ]);

    const spawned = await common.spawnPromisified(process.execPath, [
      ...flags,
      fixtures.path('test-runner', 'source-maps', 'line-lengths', 'index.js'),
    ]);
    t.assert.strictEqual(spawned.stderr, '');
    t.assert.ok(spawned.stdout.includes(report));
    t.assert.strictEqual(spawned.code, 0);
  });

  await it('should throw when a source map is missing a source file', async (t) => {
    const file = fixtures.path('test-runner', 'source-maps', 'missing-sources', 'index.js');
    const missing = fixtures.path('test-runner', 'source-maps', 'missing-sources', 'nonexistent.js');
    const spawned = await common.spawnPromisified(process.execPath, [...flags, file]);

    const error = `Cannot find '${pathToFileURL(missing)}' imported from the source map for '${pathToFileURL(file)}'`;
    t.assert.strictEqual(spawned.stderr, '');
    t.assert.ok(spawned.stdout.includes(error));
    t.assert.strictEqual(spawned.code, 1);
  });

  for (const [file, message] of [
    [fixtures.path('test-runner', 'source-maps', 'invalid-json', 'index.js'), 'is not valid JSON'],
    [fixtures.path('test-runner', 'source-maps', 'missing-map.js'), 'does not exist'],
  ]) {
    await it(`should throw when a source map ${message}`, async (t) => {
      const spawned = await common.spawnPromisified(process.execPath, [...flags, file]);

      const error = `The source map for '${pathToFileURL(file)}' does not exist or is corrupt`;
      t.assert.strictEqual(spawned.stderr, '');
      t.assert.ok(spawned.stdout.includes(error));
      t.assert.strictEqual(spawned.code, 1);
    });
  }

  await it('should report consistent source-mapped line counts regardless of merge order', async () => {
    tmpdir.refresh();

    const source = [
      '/**',
      '  Adds two numbers.',
      '*/',
      'export function add (a: number, b: number): number {',
      '  return a + b',
      '}',
      '',
    ].join('\n');
    const sourceMap = Buffer.from(JSON.stringify({
      version: 3,
      sources: ['lib.ts'],
      sourcesContent: [source],
      mappings: 'AAGO,SAAS,IAAK,GAAW,GAAmB;AACjD,SAAS,IAAI;AACb;',
      names: [],
    })).toString('base64');

    fs.writeFileSync(
      tmpdir.resolve('lib.js'),
      'function add(a, b) {\n' +
      '  return a + b;\n' +
      '}\n' +
      'export {\n' +
      '  add\n' +
      '};\n' +
      `//# sourceMappingURL=data:application/json;base64,${sourceMap}\n`,
    );
    fs.writeFileSync(
      tmpdir.resolve('calls.test.mjs'),
      "import test from 'node:test';\n" +
      "import assert from 'node:assert/strict';\n" +
      "import { add } from './lib.js';\n" +
      "test('add', () => assert.strictEqual(add(1, 2), 3));\n",
    );
    fs.writeFileSync(
      tmpdir.resolve('imports.test.mjs'),
      "import test from 'node:test';\n" +
      "import './lib.js';\n" +
      "test('import', () => {});\n",
    );

    const covCallsDir = tmpdir.resolve('cov-calls');
    const covImportsDir = tmpdir.resolve('cov-imports');
    fs.mkdirSync(covCallsDir);
    fs.mkdirSync(covImportsDir);

    const captureFlags = [
      '--enable-source-maps',
      '--test',
      '--experimental-test-coverage',
      '--test-coverage-include=lib.*',
      '--no-experimental-strip-types',
    ];

    const callsRun = await common.spawnPromisified(
      process.execPath,
      [...captureFlags, 'calls.test.mjs'],
      { cwd: tmpdir.path, env: { ...process.env, NODE_V8_COVERAGE: covCallsDir } },
    );
    assert.strictEqual(callsRun.code, 0, callsRun.stderr);

    const importsRun = await common.spawnPromisified(
      process.execPath,
      [...captureFlags, 'imports.test.mjs'],
      { cwd: tmpdir.path, env: { ...process.env, NODE_V8_COVERAGE: covImportsDir } },
    );
    assert.strictEqual(importsRun.code, 0, importsRun.stderr);

    function findLibCoverage(dir) {
      for (const name of fs.readdirSync(dir)) {
        if (!name.startsWith('coverage-') || !name.endsWith('.json')) continue;
        const data = JSON.parse(fs.readFileSync(path.join(dir, name), 'utf8'));
        if (data.result?.some((entry) => entry.url?.endsWith('/lib.js'))) {
          return path.join(dir, name);
        }
      }
      assert.fail(`Missing coverage payload for lib.js in ${dir}`);
    }

    const callsCovFile = findLibCoverage(covCallsDir);
    const importsCovFile = findLibCoverage(covImportsDir);

    const replayScript = `
      const assert = require('node:assert');
      const fs = require('node:fs');
      const { TestCoverage } = require('internal/test_runner/coverage');
      const cwd = ${JSON.stringify(tmpdir.path)};
      const files = [${JSON.stringify(callsCovFile)}, ${JSON.stringify(importsCovFile)}];
      function summarize(order) {
        const tc = new TestCoverage(cwd, undefined, {
          cwd,
          sourceMaps: true,
          coverageIncludeGlobs: ['lib.*'],
        });
        tc.getCoverageFromDirectory = () => {
          const merged = new Map();
          for (const file of order) {
            const cov = JSON.parse(fs.readFileSync(file, 'utf8'));
            tc.mergeCoverage(merged, tc.mapCoverageWithSourceMap(cov));
          }
          return Array.from(merged.values());
        };
        return tc.summary();
      }
      const first = summarize(files);
      const second = summarize([...files].reverse());
      assert.strictEqual(first.files.length, 1);
      assert.strictEqual(first.files[0].coveredLineCount, 3);
      assert.strictEqual(first.files[0].totalLineCount, 6);
      assert.ok(first.files[0].lines[3].count > 0);
      assert.deepStrictEqual(second.files, first.files);
    `;

    const replayRun = await common.spawnPromisified(
      process.execPath,
      ['--expose-internals', '-e', replayScript],
      { cwd: tmpdir.path },
    );
    assert.strictEqual(replayRun.stderr, '');
    assert.strictEqual(replayRun.code, 0);

    const combinedRun = await common.spawnPromisified(
      process.execPath,
      [
        '--enable-source-maps',
        '--test',
        '--experimental-test-coverage',
        '--test-coverage-include=lib.*',
        '--test-reporter',
        'tap',
        '--no-experimental-strip-types',
        'calls.test.mjs',
        'imports.test.mjs',
      ],
      { cwd: tmpdir.path },
    );
    assert.strictEqual(combinedRun.stderr, '');
    assert.strictEqual(combinedRun.code, 0);
    assert.ok(combinedRun.stdout.includes(generateReport([
      '# ----------------------------------------------------------',
      '# file      | line % | branch % | funcs % | uncovered lines',
      '# ----------------------------------------------------------',
      '# lib.ts    |  50.00 |   100.00 |  100.00 | 1-3',
      '# ----------------------------------------------------------',
      '# all files |  50.00 |   100.00 |  100.00 | ',
      '# ----------------------------------------------------------',
    ])), combinedRun.stdout);
  });
}).then(common.mustCall());

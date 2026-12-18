// Flags: --enable-source-maps
'use strict';

const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const { findSourceMap } = require('node:module');
const path = require('node:path');
const { pathToFileURL } = require('node:url');

tmpdir.refresh();

const offset = { line: 0, column: 0 };

// Multi-section index map: stack traces, per-section sourceRoot, disk source,
// inline sourcesContent, and module.findSourceMap() (disk and data URL).
{
  const dir = tmpdir.resolve('index');
  fs.mkdirSync(path.join(dir, 'src'), { recursive: true });
  fs.writeFileSync(path.join(dir, 'src', 'first.js'), "// first\n  throw new Error('first-from-disk');\n");

  const bundlePath = path.join(dir, 'bundle.js');
  fs.writeFileSync(bundlePath,
                   "function first() {\n  throw new Error('first');\n}\n" +
                   "function second() {\n  throw new Error('second');\n}\n" +
                   "if (require.main === module) (process.argv[2] === '2' ? second : first)();\n" +
                   '//# sourceMappingURL=bundle.js.map\n');
  fs.writeFileSync(path.join(dir, 'bundle.js.map'), JSON.stringify({
    version: 3,
    sections: [
      { offset, map: { version: 3, sourceRoot: 'src/', sources: ['first.js'], names: [], mappings: 'AAAA;AACA;AACA' } },
      {
        offset: { line: 3, column: 0 },
        map: {
          version: 3, sourceRoot: 'virtual/', sources: ['second.js'],
          sourcesContent: ["// second\n  throw new Error('second-from-content');\n"],
          names: [], mappings: 'AAAA;AACA;AACA',
        },
      },
    ],
  }));

  require(bundlePath);
  const sm = findSourceMap(bundlePath);
  const firstURL = pathToFileURL(path.join(dir, 'src', 'first.js')).href;
  const secondURL = pathToFileURL(path.join(dir, 'virtual', 'second.js')).href;
  assert.strictEqual(sm.payload.sections[0].map.sources[0], firstURL);
  assert.strictEqual(sm.payload.sections[0].map.sourceRoot, '');
  assert.strictEqual(sm.findEntry(0, 0).originalSource, firstURL);
  assert.strictEqual(sm.findEntry(3, 0).originalSource, secondURL);

  for (const [arg, fn, file, snippet] of [
    ['1', 'first', path.join(dir, 'src', 'first.js'), "throw new Error('first-from-disk');"],
    ['2', 'second', path.join(dir, 'virtual', 'second.js'), "throw new Error('second-from-content');"],
  ]) {
    const run = spawnSync(process.execPath, ['--enable-source-maps', bundlePath, arg], { encoding: 'utf8' });
    assert.notStrictEqual(run.status, 0);
    assert.ok(run.stderr.includes(`at ${fn} (${file}:2:1)`), run.stderr);
    assert.ok(run.stderr.includes(snippet), run.stderr);
  }

  const encoded = Buffer.from(JSON.stringify({
    version: 3,
    sections: [{ offset, map: { version: 3, sources: ['inline-orig.js'], mappings: 'AAAA' } }],
  })).toString('base64');
  const inlineFile = path.join(dir, 'inline.js');
  fs.writeFileSync(inlineFile, `module.exports = 1;\n//# sourceMappingURL=data:application/json;base64,${encoded}\n`);
  require(inlineFile);
  assert.strictEqual(
    findSourceMap(inlineFile)?.findEntry(0, 0).originalSource,
    pathToFileURL(path.join(dir, 'inline-orig.js')).href,
  );
}

// Malformed index source maps and non-array sources are ignored cleanly.
{
  const dir = tmpdir.resolve('malformed');
  fs.mkdirSync(dir, { recursive: true });
  const badSources = { 0: 'a.js', length: 1 };
  const badMaps = [
    { version: 3, sections: [null] },
    { version: 3, sections: [{ offset, map: { version: 3 } }] },
    { version: 3, sections: [{ offset, map: { version: 3, sources: badSources, mappings: 'AAAA' } }] },
    { version: 3, sources: badSources, mappings: 'AAAA' },
  ];
  for (let i = 0; i < badMaps.length; ++i) {
    const filePath = path.join(dir, `bad-${i}.js`);
    fs.writeFileSync(filePath, `module.exports = ${i};\n//# sourceMappingURL=bad-${i}.js.map\n`);
    fs.writeFileSync(path.join(dir, `bad-${i}.js.map`), JSON.stringify(badMaps[i]));
    require(filePath);
    assert.strictEqual(findSourceMap(filePath), undefined);
  }
}

// Test runner coverage works with index source maps.
if (common.hasInspector) {
  const dir = tmpdir.resolve('coverage');
  fs.mkdirSync(dir, { recursive: true });
  const bundleFile = path.join(dir, 'cov.js');
  const source = "const test = require('node:test');\ntest('index map coverage', () => {});\n";
  fs.writeFileSync(bundleFile, `${source}//# sourceMappingURL=cov.js.map\n`);
  const map = { version: 3, sources: ['original.js'], sourcesContent: [source], mappings: 'AAAA;AACA' };
  fs.writeFileSync(path.join(dir, 'cov.js.map'), JSON.stringify({ version: 3, sections: [{ offset, map }] }));
  const env = { ...process.env };
  delete env.NODE_V8_COVERAGE;
  const run = spawnSync(
    process.execPath,
    ['--enable-source-maps', '--test', '--experimental-test-coverage', '--test-reporter', 'tap', bundleFile],
    { cwd: dir, encoding: 'utf8', env },
  );
  assert.strictEqual(run.status, 0, run.stderr + run.stdout);
  assert.strictEqual(run.stderr, '');
  assert.match(run.stdout, /# original\.js\s+\|\s+100\.00\s+\|/);
  assert.doesNotMatch(run.stdout, /# cov\.js\s+\|/);
}

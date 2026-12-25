// Flags: --enable-source-maps
'use strict';

require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('node:assert');
const fs = require('node:fs');
const { findSourceMap } = require('node:module');
const path = require('node:path');
const { pathToFileURL } = require('node:url');

tmpdir.refresh();

const srcDir = path.join(tmpdir.path, 'src');
const distDir = path.join(tmpdir.path, 'dist');
fs.mkdirSync(srcDir);
fs.mkdirSync(distDir);

const expectedSrcURL = pathToFileURL(path.join(srcDir, 'index.js')).href;
const expectedDistURL = pathToFileURL(path.join(distDir, 'index.js')).href;
fs.writeFileSync(path.join(srcDir, 'index.js'), 'module.exports = 1;\n');
fs.writeFileSync(path.join(distDir, 'index.js'), 'module.exports = 1;\n');

// File-based source maps: sourceRoot without trailing '/', with trailing '/', and empty.
const cases = [
  { name: 'no-slash', sourceRoot: '../src', expected: expectedSrcURL },
  { name: 'with-slash', sourceRoot: '../src/', expected: expectedSrcURL },
  { name: 'empty', sourceRoot: '', expected: expectedDistURL },
];

for (const { name, sourceRoot, expected } of cases) {
  const jsPath = path.join(distDir, `${name}.js`);
  const mapPath = path.join(distDir, `${name}.js.map`);
  fs.writeFileSync(jsPath, `module.exports = 1;\n//# sourceMappingURL=${name}.js.map\n`);
  fs.writeFileSync(mapPath, JSON.stringify({
    version: 3,
    sourceRoot,
    sources: ['index.js'],
    names: [],
    mappings: 'AAAA',
  }));
  require(jsPath);
  const sm = findSourceMap(jsPath);
  assert.ok(sm);
  assert.deepStrictEqual(sm.payload.sources, [expected]);
  assert.strictEqual(sm.payload.sourceRoot, '');
}

// Inline data URL source map with sourceRoot missing a trailing '/'.
{
  const map = JSON.stringify({
    version: 3,
    sourceRoot: '../src',
    sources: ['index.js'],
    names: [],
    mappings: 'AAAA',
  });
  const encoded = Buffer.from(map).toString('base64');
  const jsPath = path.join(distDir, 'inline.js');
  fs.writeFileSync(
    jsPath,
    `module.exports = 1;\n//# sourceMappingURL=data:application/json;base64,${encoded}\n`,
  );
  require(jsPath);
  const sm = findSourceMap(jsPath);
  assert.ok(sm);
  assert.deepStrictEqual(sm.payload.sources, [expectedSrcURL]);
  assert.strictEqual(sm.payload.sourceRoot, '');
}

'use strict';

// Package exports and imports must reject '.' and '..' segments even when
// they contain ASCII tab or newline characters, which the URL parser removes
// before normalizing dot segments.

const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const fs = require('fs');
const path = require('path');

tmpdir.refresh();

const pkgDir = tmpdir.resolve('node_modules', 'pkg');
fs.mkdirSync(path.join(pkgDir, 'lib', 'nested'), { recursive: true });
fs.writeFileSync(tmpdir.resolve('outside.js'), 'module.exports = "outside";');
fs.writeFileSync(path.join(pkgDir, 'lib', 'nested', 'ok.js'),
                 'module.exports = "ok";');
fs.writeFileSync(path.join(pkgDir, 'package.json'), JSON.stringify({
  name: 'pkg',
  exports: {
    './loader': './loader.js',
    './pattern/*': './lib/nested/*',
    './bad-target': './lib/nested/..\t/..\t/..\t/..\t/outside.js',
  },
  imports: {
    '#pattern/*': './lib/nested/*',
  },
}));
fs.writeFileSync(path.join(pkgDir, 'loader.js'), [
  'exports.require = (specifier) => require(specifier);',
  'exports.import = (specifier) => import(specifier);',
].join('\n'));

const loader = require(path.join(pkgDir, 'loader.js'));

(async () => {
  // Valid subpaths keep working.
  assert.strictEqual(loader.require('pkg/pattern/ok.js'), 'ok');
  assert.strictEqual(loader.require('#pattern/ok.js'), 'ok');
  assert.strictEqual((await loader.import('pkg/pattern/ok.js')).default, 'ok');
  assert.strictEqual((await loader.import('#pattern/ok.js')).default, 'ok');

  for (const ch of ['\t', '\n', '\r']) {
    const up = `..${ch}/`;
    const traversal = up.repeat(4) + 'outside.js';
    const specifiers = [
      'pkg/pattern/' + traversal,
      '#pattern/' + traversal,
      `pkg/pattern/.${ch}/ok.js`,
      `#pattern/.${ch}/ok.js`,
    ];
    for (const specifier of specifiers) {
      const expected = { code: 'ERR_INVALID_MODULE_SPECIFIER' };
      const message = JSON.stringify(specifier);
      assert.throws(() => loader.require(specifier), expected, message);
      await assert.rejects(loader.import(specifier), expected, message);
    }
  }

  const expected = { code: 'ERR_INVALID_PACKAGE_TARGET' };
  assert.throws(() => loader.require('pkg/bad-target'), expected);
  await assert.rejects(loader.import('pkg/bad-target'), expected);
})().then(common.mustCall());

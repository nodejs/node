'use strict';

// Extraction must never write outside of the extraction directory, whatever
// the archive says.

const common = require('../common');

if (!common.canCreateSymLink()) {
  common.skip('insufficient privileges to create symbolic links');
}

const assert = require('node:assert');
const fs = require('node:fs');
const { join } = require('node:path');
const { Readable } = require('node:stream');
const { pipeline } = require('node:stream/promises');
const { test } = require('node:test');
const { extractTar, extractTarSync, createTarExtractStream } = require('node:zlib');
const tmpdir = require('../common/tmpdir');
const { makeTar, tempDir } = require('../common/tar');

tmpdir.refresh();

const modes = {
  async: (tar, options) => extractTar(tar, options),
  sync: async (tar, options) => extractTarSync(tar, options),
  stream: (tar, options) => pipeline(Readable.from([tar]), createTarExtractStream(options)),
};

function setup() {
  const root = tempDir();
  const cwd = join(root, 'cwd');
  const outside = join(root, 'outside');
  fs.mkdirSync(cwd);
  fs.mkdirSync(outside);
  return { root, cwd, outside };
}

const kUnsafe = 'ERR_TAR_UNSAFE_ENTRY';

for (const { 0: name, 1: run } of Object.entries(modes)) {
  test(`${name}: '..' paths are refused`, async () => {
    const { root, cwd } = setup();
    const warnings = [];
    const tar = makeTar([
      { name: '../escape.txt', data: 'x' },
      { name: 'a/../../escape2.txt', data: 'x' },
      { name: 'long', pax: { path: 'b/../../escape3.txt' }, data: 'x' },
      { name: 'long', gnuLongPath: '../escape4.txt', data: 'x' },
    ]);
    await run(tar, { cwd, onwarn: (err) => warnings.push(err.code) });
    for (const file of ['escape.txt', 'escape2.txt', 'escape3.txt', 'escape4.txt']) {
      assert.strictEqual(fs.existsSync(join(root, file)), false);
    }
    assert.deepStrictEqual(fs.readdirSync(cwd), []);
    assert.deepStrictEqual(warnings, [kUnsafe, kUnsafe, kUnsafe, kUnsafe]);
  });

  test(`${name}: absolute paths are made relative`, async () => {
    const { root, cwd } = setup();
    const target = join(root, 'abs.txt');
    const warnings = [];
    await run(makeTar([{ name: 'x', pax: { path: target }, data: 'x' }]),
              { cwd, onwarn: (err) => warnings.push(err.message) });
    assert.strictEqual(fs.existsSync(target), false);
    assert.strictEqual(fs.readFileSync(join(cwd, target.replace(/^[a-zA-Z]:/, '')), 'utf8'), 'x');
    assert.deepStrictEqual(warnings, ['refusing to extract tar entry: absolute path made relative']);
    // Informative: it is not an error when strict.
    const { cwd: cwd2 } = setup();
    await run(makeTar([{ name: 'x', pax: { path: target }, data: 'x' }]), { cwd: cwd2, strict: true });
    assert.strictEqual(fs.existsSync(target), false);
  });

  test(`${name}: no writing through a symlink from the archive`, async () => {
    const { cwd, outside } = setup();
    const warnings = [];
    await run(makeTar([
      { name: 'evil', type: 'symlink', linkname: outside },
      { name: 'evil/pwned.txt', data: 'gotcha' },
      { name: 'evil/sub/pwned.txt', data: 'gotcha' },
      { name: 'evil/dir/', type: 'dir' },
    ]), { cwd, onwarn: (err) => warnings.push(err.code) });
    assert.deepStrictEqual(fs.readdirSync(outside), []);
    assert.deepStrictEqual(warnings, [kUnsafe, kUnsafe, kUnsafe]);
  });

  test(`${name}: no writing through a symlink replacing a directory`, async () => {
    const { cwd, outside } = setup();
    await run(makeTar([
      { name: 'd/', type: 'dir' },
      { name: 'd', type: 'symlink', linkname: outside },
      { name: 'd/pwned.txt', data: 'gotcha' },
    ]), { cwd });
    assert.deepStrictEqual(fs.readdirSync(outside), []);
  });

  test(`${name}: no writing through a pre-existing symlink`, async () => {
    const { cwd, outside } = setup();
    fs.symlinkSync(outside, join(cwd, 'pre'));
    fs.writeFileSync(join(outside, 'target.txt'), 'original');
    fs.symlinkSync(join(outside, 'target.txt'), join(cwd, 'leaf'));
    await run(makeTar([
      { name: 'pre/pwned.txt', data: 'gotcha' },
      { name: 'leaf', data: 'overwritten?' },
    ]), { cwd });
    assert.strictEqual(fs.existsSync(join(outside, 'pwned.txt')), false);
    assert.strictEqual(fs.readFileSync(join(outside, 'target.txt'), 'utf8'), 'original');
    // The leaf symlink itself was replaced by a regular file.
    assert.strictEqual(fs.lstatSync(join(cwd, 'leaf')).isFile(), true);
  });

  test(`${name}: hard links cannot point outside`, async () => {
    const { cwd, outside } = setup();
    fs.writeFileSync(join(outside, 'secret'), 'secret');
    await run(makeTar([
      { name: 'h1', type: 'link', linkname: '../outside/secret' },
      { name: 'h2', type: 'link', gnuLongLink: join(outside, 'secret') },
    ]), { cwd });
    assert.strictEqual(fs.existsSync(join(cwd, 'h1')), false);
    // Absolute targets are made relative to cwd, where they do not exist.
    assert.strictEqual(fs.existsSync(join(cwd, 'h2')), false);
  });

  test(`${name}: hard links cannot go through symlinks`, async () => {
    const { cwd, outside } = setup();
    fs.writeFileSync(join(outside, 'secret'), 'secret');
    await run(makeTar([
      { name: 's', type: 'symlink', linkname: outside },
      { name: 'h', type: 'link', linkname: 's/secret' },
      { name: 'h', data: 'overwrite' },
      { name: 'direct', type: 'symlink', linkname: join(outside, 'secret') },
      { name: 'h2', type: 'link', linkname: 'direct' },
      { name: 'h2', data: 'overwrite' },
    ]), { cwd });
    assert.strictEqual(fs.readFileSync(join(outside, 'secret'), 'utf8'), 'secret');
  });

  test(`${name}: writing a file over an existing hard link does not change the other link`, async () => {
    const { cwd, outside } = setup();
    fs.writeFileSync(join(outside, 'shared'), 'shared');
    fs.linkSync(join(outside, 'shared'), join(cwd, 'f'));
    await run(makeTar([{ name: 'f', data: 'new' }]), { cwd });
    assert.strictEqual(fs.readFileSync(join(outside, 'shared'), 'utf8'), 'shared');
    assert.strictEqual(fs.readFileSync(join(cwd, 'f'), 'utf8'), 'new');
  });

  test(`${name}: maxDepth`, async () => {
    const { cwd } = setup();
    const warnings = [];
    await run(makeTar([{ name: 'a/b/c/d/e.txt', data: 'x' }, { name: 'a/./b//c/../c/d/e.txt', data: 'x' }]),
              { cwd, maxDepth: 3, preservePaths: true, onwarn: (err) => warnings.push(err.code) });
    assert.strictEqual(fs.existsSync(join(cwd, 'a')), false);
    assert.deepStrictEqual(warnings, [kUnsafe, kUnsafe]);
  });

  test(`${name}: an entry cannot replace cwd`, async () => {
    const { cwd } = setup();
    const warnings = [];
    await run(makeTar([{ name: './', type: 'symlink', linkname: '/' }, { name: '.', data: 'x' }]),
              { cwd, onwarn: (err) => warnings.push(err.code) });
    assert.strictEqual(fs.lstatSync(cwd).isDirectory(), true);
    assert.deepStrictEqual(warnings, [kUnsafe, kUnsafe]);
  });

  test(`${name}: null bytes in paths and link targets are refused`, async () => {
    const { cwd } = setup();
    const warnings = [];
    await run(makeTar([
      { name: 'x', pax: { path: 'a\0b' }, data: 'x' },
      { name: 'l', type: 'symlink', linkname: 'x', pax: { linkpath: 'a\0b' } },
      { name: 'h', type: 'link', linkname: 'x', pax: { linkpath: 'a\0b' } },
      { name: 'empty', type: 'symlink', linkname: '' },
    ]), { cwd, onwarn: (err) => warnings.push(err.code) });
    assert.deepStrictEqual(fs.readdirSync(cwd), []);
    // The parser drops a link without a target.
    assert.deepStrictEqual(warnings, [kUnsafe, kUnsafe, kUnsafe, 'ERR_TAR_INVALID_ENTRY']);
  });
}

test('preservePaths allows absolute paths and ..', async () => {
  const { root, cwd } = setup();
  const target = join(root, 'abs.txt');
  await extractTar(makeTar([{ name: 'x', pax: { path: target }, data: 'x' }]), { cwd, preservePaths: true });
  assert.strictEqual(fs.readFileSync(target, 'utf8'), 'x');
  const target2 = join(root, 'abs2.txt');
  extractTarSync(makeTar([{ name: 'x', pax: { path: target2 }, data: 'y' }]), { cwd, preservePaths: true });
  assert.strictEqual(fs.readFileSync(target2, 'utf8'), 'y');
  await extractTar(makeTar([{ name: '../up.txt', data: 'z' }]), { cwd, preservePaths: true });
  assert.strictEqual(fs.readFileSync(join(root, 'up.txt'), 'utf8'), 'z');
});

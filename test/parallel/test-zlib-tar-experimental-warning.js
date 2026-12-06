'use strict';

// The zlib tar archive API is experimental and must warn when it is *used*,
// but importing or requiring node:zlib - or merely accessing a tar export, as
// the ESM loader does when building its named-export bindings - must not
// warn. See lib/zlib.js.

require('../common');

const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const { test } = require('node:test');

const WARNING = /ExperimentalWarning: The zlib tar archive API/;

function run(...args) {
  return spawnSync(process.execPath, args, { encoding: 'utf8' });
}

test('importing node:zlib (ESM) does not emit the tar experimental warning', () => {
  const src = "import 'node:zlib';\n" +
    "import { TarParser, TarEntry, listTar, extractTar } from 'node:zlib';\n" +
    'void TarParser; void TarEntry; void listTar; void extractTar;';
  const r = run('--input-type=module', '-e', src);
  assert.strictEqual(r.status, 0, r.stderr);
  assert.doesNotMatch(r.stderr, WARNING);
});

test('requiring node:zlib and only reading tar exports does not warn', () => {
  const src = "const z = require('zlib');\n" +
    'void z.TarParser; void z.TarEntry; void z.listTar; void z.tarEntries;\n' +
    'void ({} instanceof z.TarParser);'; // The instanceof check must not warn.
  const r = run('-e', src);
  assert.strictEqual(r.status, 0, r.stderr);
  assert.doesNotMatch(r.stderr, WARNING);
});

for (const use of [
  'z.listTarSync(Buffer.alloc(1024))',
  'z.listTar(Buffer.alloc(1024))',
  'z.extractTarSync(Buffer.alloc(1024))',
  'z.extractTar(Buffer.alloc(1024))',
  'z.createTarExtractStream().destroy()',
  'z.tarEntries(Buffer.alloc(1024))',
  'new z.TarParser()',
  "z.TarEntry.create('a', Buffer.alloc(0))",
  "z.TarEntry.createStream('a', [], { size: 0 })",
  "z.TarEntry.createSymlink('a', 'b')",
  "z.TarEntry.createLink('a', 'b')",
  'z.createTarArchive([]).destroy()',
  'z.createTarArchiveSync([])',
  'z.tarFiles([]).destroy()',
]) {
  test(`${use} emits the experimental warning`, () => {
    const r = run('-e', `const z = require('zlib'); ${use};`);
    assert.strictEqual(r.status, 0, r.stderr);
    assert.match(r.stderr, WARNING);
    assert.strictEqual(r.stderr.match(/ExperimentalWarning/g).length, 1);
  });
}

test('using a tar export emits the experimental warning (ESM)', () => {
  const src = "import { listTarSync } from 'node:zlib';\nlistTarSync(Buffer.alloc(1024));";
  const r = run('--input-type=module', '-e', src);
  assert.strictEqual(r.status, 0, r.stderr);
  assert.match(r.stderr, WARNING);
});

test('the exports keep their names and identity', () => {
  const zlib = require('node:zlib');
  for (const name of ['listTar', 'listTarSync', 'extractTar', 'extractTarSync', 'createTarExtractStream',
                      'tarEntries', 'TarParser', 'TarEntry', 'createTarArchive', 'createTarArchiveSync',
                      'tarFiles']) {
    assert.strictEqual(zlib[name].name, name);
  }
  const parser = new zlib.TarParser();
  assert.ok(parser instanceof zlib.TarParser);
  assert.strictEqual(zlib.TarEntry.create.name, 'create');
  assert.ok(zlib.listTarSync(Buffer.alloc(1024)).every((e) => e instanceof zlib.TarEntry));
  assert.ok(zlib.TarEntry.createSymlink('a', 'b') instanceof zlib.TarEntry);
  assert.ok(Object.keys(zlib).includes('extractTar'));
});

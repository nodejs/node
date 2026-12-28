// Flags: --expose-internals
'use strict';

require('../common');
const assert = require('node:assert/strict');
const { getBuiltinAPI } = require('internal/modules/builtin_types');
const fs = require('node:fs');
const { getBuiltinTypes } = require('node:module');
const tmpdir = require('../common/tmpdir');
const { spawnSyncAndAssert } = require('../common/child_process');

const { modules } = getBuiltinAPI();
const children = modules['node:child_process'].entries;
const spawn = children.find((entry) => entry.name === 'spawnSync');
const options = spawn.parameters.find((param) => param.name === 'options');
assert(options.properties.some((field) => field.name === 'cwd'));
assert(!options.properties.some((field) => field.name === 'stdout'));
assert(spawn.returnProperties.some((field) => field.name === 'stdout'));
assert.strictEqual(spawn.parameters[1].endGroup, true);
assert.strictEqual(children.find((entry) => entry.kind === 'class').extends, 'EventEmitter');
assert(modules['node:util'].entries.find((entry) => entry.name === '_extend').deprecated);
assert(!modules['node:child_process'].entries.some((entry) => entry.name === 'normalizeSpawnArguments'));
assert.doesNotMatch(getBuiltinTypes(), /node:internal\/|internalBinding|primordials/);
assert(modules['node:inspector/promises']?.entries.some((entry) => entry.name === 'open') ??
       !process.features.inspector);
assert(modules['node:net/promises'].entries.some((entry) => entry.name === 'isIP'));
spawnSyncAndAssert(process.execPath, [
  '--experimental-vm-modules', '--no-experimental-web-worker', '--no-experimental-webstorage', '--print-types',
], { maxBuffer: 4 * 1024 * 1024 }, {
  stdout(output) {
    assert.match(output, /class SourceTextModule /);
    assert.doesNotMatch(output, /declare var (Worker|Storage|sessionStorage|localStorage):/);
  },
});

tmpdir.refresh();
const cwd = tmpdir.path;
const init = ['--init-types'];
const file = tmpdir.resolve('types', 'node', 'index.d.ts');
const manifest = tmpdir.resolve('types', 'node', 'package.json');
const config = tmpdir.resolve('tsconfig.json');
spawnSyncAndAssert(process.execPath, ['--no-experimental-stream-iter', ...init], { cwd }, {});
const previous = fs.readFileSync(file, 'utf8');
assert.doesNotMatch(previous, /declare module 'node:stream\/iter'/);
assert.strictEqual(JSON.parse(fs.readFileSync(manifest)).name, '@types/node');
const project = JSON.parse(fs.readFileSync(config));
assert.deepStrictEqual(project.compilerOptions.lib, ['esnext']);
assert(project.exclude.includes('types/node'));

// Switching the set of built-ins produces a new declaration, just like an upgrade.
const update = ['--experimental-stream-iter', ...init];
fs.writeFileSync(file, previous.replaceAll('\n', '\r\n'));
fs.writeFileSync(manifest, fs.readFileSync(manifest, 'utf8').replaceAll('\n', '\r\n'));
spawnSyncAndAssert(process.execPath, update, { cwd }, {});
const updated = fs.readFileSync(file, 'utf8');
assert.match(updated, /declare module 'node:stream\/iter'/);
spawnSyncAndAssert(process.execPath, update, { cwd }, {});
assert.strictEqual(fs.readFileSync(file, 'utf8'), updated);

const edited = updated.replace('interface Process ', 'interface CustomProcess ');
assert.notStrictEqual(edited, updated);
fs.writeFileSync(file, edited);
spawnSyncAndAssert(process.execPath, init, { cwd }, { status: 1, stderr: /already exists/ });
assert.strictEqual(fs.readFileSync(file, 'utf8'), edited);
fs.writeFileSync(file, previous);
fs.writeFileSync(manifest, '{}');
spawnSyncAndAssert(process.execPath, update, { cwd }, { status: 1, stderr: /already exists/ });
assert.strictEqual(fs.readFileSync(manifest, 'utf8'), '{}');
assert.strictEqual(fs.readFileSync(file, 'utf8'), previous);

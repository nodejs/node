// Flags: --expose-internals
'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const { getBuiltinAPI } = require('internal/modules/builtin_types');
const fs = require('node:fs');
const { getBuiltinTypes, isBuiltin } = require('node:module');
const { spawnSyncAndAssert } = require('../common/child_process');
const tmpdir = require('../common/tmpdir');

assert.strictEqual(require('node:module').getBuiltinAPI, undefined);
const api = getBuiltinAPI();
assert.strictEqual(api.version, process.version);
assert(api.globals.some((entry) => entry.name === 'process'));
assert.deepStrictEqual(api.modules['node:path'].specifiers, ['node:path', 'path']);
assert.deepStrictEqual(api.modules['node:test'].specifiers, ['node:test']);
assert.strictEqual(api.modules['node:internal/fs/utils'], undefined);
assert.strictEqual(api.modules['node:_http_agent'], undefined);
for (const [id, { specifiers }] of Object.entries(api.modules)) {
  assert(id.startsWith('node:'));
  assert(specifiers.includes(id));
  for (const specifier of specifiers) assert(isBuiltin(specifier), specifier);
}

const path = api.modules['node:path'].entries;
const join = path.find((entry) => entry.name === 'join');
assert.strictEqual(join.kind, 'method');
assert.strictEqual(join.returns, 'string');
assert.deepStrictEqual(join.parameters, [
  { name: 'paths', type: 'string', summary: 'A sequence of path segments', optional: true, rest: true },
]);
const basename = path.find((entry) => entry.name === 'basename');
assert.strictEqual(basename.parameters[1].optional, true);
assert(api.modules['node:module'].entries.some((entry) => entry.name === 'getBuiltinTypes'));
assert(api.modules['node:fs/promises'].entries.some((entry) => entry.name === 'readFile'));
assert(api.modules['node:test/reporters'].entries.some((entry) => entry.name === 'tap'));

join.name = 'changed';
const fresh = getBuiltinAPI().modules['node:path'].entries;
assert.strictEqual(fresh.find((entry) => entry.name === 'join').returns, 'string');

const types = getBuiltinTypes();
assert.strictEqual(getBuiltinTypes(), types);
assert.match(types, /declare module 'node:fs'/);
assert.match(types, /declare module 'path'/);
assert.doesNotMatch(types, /declare module '(?:test|node:\*|node:internal\/[^']*)'/);
const options = { maxBuffer: 4 * 1024 * 1024 };
spawnSyncAndAssert(process.execPath, ['--print-types'], options, { stdout: types });
spawnSyncAndAssert(process.execPath, ['--expose-internals', '--print-types'], options, { stdout: types });
spawnSyncAndAssert(process.execPath, ['--experimental-stream-iter', '--print-types'], options, {
  stdout: /declare module 'node:stream\/iter'/,
});
spawnSyncAndAssert(process.execPath, [
  '--no-experimental-stream-iter', '--expose-internals', '-p',
  'Object.hasOwn(require("internal/modules/builtin_types").getBuiltinAPI().modules, "node:stream/iter")',
], { stdout: 'false\n' });
spawnSyncAndAssert(process.execPath, ['--print-types', '--init-types'], {
  status: 9,
  stderr: /--print-types cannot be used with --init-types/,
});

tmpdir.refresh();
const init = ['--init-types'];
const cwd = tmpdir.path;
const config = tmpdir.resolve('tsconfig.json');
const file = tmpdir.resolve('types', 'node', 'index.d.ts');
fs.writeFileSync(tmpdir.resolve('preload.cjs'), 'throw new Error("unexpected preload");');
spawnSyncAndAssert(process.execPath, ['-r', './preload.cjs', '--print-types'], { ...options, cwd }, { stdout: types });
const env = { ...process.env, NODE_OPTIONS: '--require=./preload.cjs --import=./preload.cjs' };
spawnSyncAndAssert(process.execPath, ['--print-types'], { ...options, cwd, env }, { stdout: types });
spawnSyncAndAssert(process.execPath, init, { cwd }, { stdout: /Created tsconfig\.json/ });
spawnSyncAndAssert(process.execPath, init, { cwd, env }, { stdout: /Kept existing tsconfig\.json/ });
spawnSyncAndAssert(process.execPath, ['--require', './preload.cjs', ...init], { cwd }, {});
assert.strictEqual(fs.readFileSync(file, 'utf8'), types);
assert.deepStrictEqual(JSON.parse(fs.readFileSync(config)).compilerOptions.types, ['node']);
assert(!fs.existsSync(tmpdir.resolve('node_modules')));

fs.writeFileSync(config, '{}');
spawnSyncAndAssert(process.execPath, init, { cwd }, { stdout: /Kept existing tsconfig\.json/ });
assert.strictEqual(fs.readFileSync(config, 'utf8'), '{}');
fs.writeFileSync(file, 'existing declaration');
spawnSyncAndAssert(process.execPath, init, { cwd }, { status: 1, stderr: /already exists/ });
assert.strictEqual(fs.readFileSync(file, 'utf8'), 'existing declaration');

if (!common.isWindows) {
  tmpdir.refresh();
  fs.mkdirSync(tmpdir.resolve('other'));
  fs.symlinkSync('other', tmpdir.resolve('types'));
  spawnSyncAndAssert(process.execPath, init, { cwd }, { status: 1, stderr: /must be a directory/ });
  assert.deepStrictEqual(fs.readdirSync(tmpdir.resolve('other')), []);
}

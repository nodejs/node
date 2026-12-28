// Flags: --expose-internals --experimental-vm-modules --experimental-stream-iter --experimental-bench
'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const { getBuiltinTypes } = require('node:module');
const { generateTypes, getBuiltinAPI } = require('internal/modules/builtin_types');

const unresolved = new Set();
assert.strictEqual(generateTypes(unresolved), getBuiltinTypes());
assert.deepStrictEqual([...unresolved], []);

const api = getBuiltinAPI();
assert.doesNotMatch(getBuiltinTypes(), /\{(?:Buffer|Uint8Array|URL)\}/);
// Check re-exports against the running binary. Each of these modules shares
// signatures with another API or lists its exports without individual headings.
const reexports = ['node:bench/reporters', 'node:test/reporters', 'node:net/promises'];
if (common.hasInspector) reexports.push('node:inspector/promises');
if (common.hasSQLite) reexports.push('node:sqlite');
for (const id of reexports) {
  const builtin = require(id);
  const names = new Set();
  for (const entry of api.modules[id].entries) {
    if (entry.className || entry.typeOnly) continue;
    names.add(entry.owner?.split('.')[1] ?? entry.name);
    if (entry.aliasOf) assert.strictEqual(builtin[entry.name], builtin[entry.aliasOf]);
  }
  assert.deepStrictEqual(names, new Set(Object.keys(builtin)), id);
}
const test = require('node:test');
const shorthands = api.modules['node:test'].entries.filter((entry) => entry.owner === 'suite');
assert.deepStrictEqual(shorthands.map((entry) => entry.name).sort(), Object.keys(test.suite).sort());
for (const { name } of shorthands) assert.strictEqual(typeof test[name], 'function', name);

const childProcess = require('node:child_process');
const { promisify } = require('node:util');
for (const entry of api.modules['node:child_process'].entries) {
  if (entry.kind !== 'method' || entry.className) continue;
  assert.strictEqual(!!entry.customPromisify, !!childProcess[entry.name][promisify.custom], entry.name);
}

const files = api.modules['node:fs/promises'].entries;
const read = files.find((entry) => entry.signature === 'filehandle.read([options])');
assert.strictEqual(read.resolves, 'Object');
assert.strictEqual(read.returnProperties.find((p) => p.name === 'buffer').reference, 'options.buffer');
assert.strictEqual(files.find((entry) => entry.name === 'mkdtempDisposable').resolves, 'Object');
const writer = files.find((entry) => entry.signature === 'filehandle.writer([options])');
assert.strictEqual(writer.returnProperties.find((field) => field.name === 'write').returns, 'Promise<undefined>');
const workers = api.modules['node:worker_threads'].entries;
assert.strictEqual(workers.find((entry) => entry.signature === 'worker.terminate()').resolves, 'integer|undefined');
const util = api.modules['node:util'].entries;
assert.strictEqual(util.find((entry) => entry.name === 'getSystemErrorMap').returns, 'Map<integer, [string, string]>');

if (common.hasCrypto) {
  const { algorithmDictionaryMembers } = require('internal/crypto/webidl');
  const entries = api.modules['node:crypto'].entries;
  for (const [name, dictionary] of Object.entries(algorithmDictionaryMembers)) {
    // RsaKeyGenParams is the base dictionary for RsaHashedKeyGenParams.
    const type = name === 'RsaKeyGenParams' ? 'RsaHashedKeyGenParams' : name;
    assert(entries.some((e) => e.kind === 'class' && e.typeOnly && e.name === type), type);
    for (const key of Object.keys(dictionary)) {
      assert(entries.some((e) => e.className === type && e.name === key && !e.static && e.type), `${type}.${key}`);
    }
  }
}

// Check documented signatures, including methods implemented in C++.
const missing = [];
for (const [id, { entries }] of Object.entries({ ...api.modules, globals: { entries: api.globals } })) {
  for (const entry of entries) {
    if (entry.kind === 'constructor') {
      assert.strictEqual(entry.className, entry.name, entry.signature);
    }
    if (entry.kind === 'property' && !entry.type && !entry.aliasOf) {
      missing.push(`${id}: ${entry.signature} property type`);
    }
    for (const param of entry.parameters ?? []) {
      if (param.type === 'unknown') {
        missing.push(`${id}: ${entry.signature} parameter ${param.name}`);
      }
    }
    if (entry.kind === 'method' && !entry.returns && !entry.aliasOf &&
        !entry.overloads?.every((variant) => variant.returns)) {
      missing.push(`${id}: ${entry.signature}`);
    }
    const type = entry.returns ?? entry.type;
    if (type === 'Promise' && !entry.resolves) {
      missing.push(`${id}: ${entry.signature} fulfillment type`);
    }
    if ((type === 'Iterator' || type === 'AsyncIterator' || type === 'AsyncIterableIterator') && !entry.yields) {
      missing.push(`${id}: ${entry.signature} element type`);
    }
  }
}
assert.deepStrictEqual(missing, []);

// A JS function marked as returning undefined may still return a value.
// Ignore nested functions and forwarded calls whose result is not statically
// known (e.g. fs.writeFileSync forwarding to a native binding).
const { parse } = require('internal/deps/acorn/acorn/dist/acorn');
const sources = process.binding('natives');
function returnsValue(node) {
  if (node === null || typeof node !== 'object' ||
      node.type === 'FunctionDeclaration' || node.type === 'FunctionExpression' ||
      node.type === 'ArrowFunctionExpression' || node.type === 'ClassDeclaration' || node.type === 'ClassExpression') {
    return false;
  }
  if (node.type === 'ReturnStatement') {
    const value = node.argument;
    return value !== null && value.type !== 'CallExpression' &&
      !(value.type === 'UnaryExpression' && value.operator === 'void') &&
      !(value.type === 'Identifier' && value.name === 'undefined');
  }
  return Object.values(node).some(returnsValue);
}
const mismatches = [];

for (const [id, { entries }] of Object.entries(api.modules)) {
  const name = id.slice(5);
  const source = sources[name];
  if (!source) continue;
  const methods = entries.filter((entry) =>
    entry.kind === 'method' && !entry.owner && !entry.className && entry.returns === 'undefined' &&
    !entry.overloads && !entry.aliasOf);
  if (methods.length === 0) continue;
  const ast = parse(source, { ecmaVersion: 'latest', allowReturnOutsideFunction: true });
  for (const node of ast.body) {
    if (node.type !== 'FunctionDeclaration' || !methods.some((e) => e.name === node.id.name)) continue;
    if (node.async || node.generator || returnsValue(node.body)) {
      mismatches.push(`${id}.${node.id.name}()`);
    }
  }
}

assert.deepStrictEqual(mismatches, []);

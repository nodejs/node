// Flags: --expose-internals
'use strict';

// ModuleWrap keeps imported ModuleWraps in an internal array so
// instantiation can resolve the graph. That array used to stay after
// instantiation and pin every dependency for as long as its importer
// stayed alive, including dependencies that were never passed to
// instantiate() directly.
//
// Keep the middle module reachable and check that the root and the leaf
// can be collected. Behavior checks below cover a second instantiate(),
// top-level await, and import attributes.

const common = require('../common');
const assert = require('node:assert');
const { internalBinding } = require('internal/test/binding');
const {
  ModuleWrap,
  kEvaluationPhase,
} = internalBinding('module_wrap');
const { checkIfCollectableByCounting } = require('../common/gc');

const retained = [];

async function runIteration(i) {
  const leaf = new ModuleWrap(
    `file:///leaf-${i}.mjs`,
    undefined,
    'export const n = 1;',
    0,
    0,
  );
  const mid = new ModuleWrap(
    `file:///mid-${i}.mjs`,
    undefined,
    'import { n } from "leaf"; export const m = n;',
    0,
    0,
  );
  const root = new ModuleWrap(
    `file:///root-${i}.mjs`,
    undefined,
    'import { m } from "mid"; export const r = m;',
    0,
    0,
  );
  mid.link([leaf]);
  root.link([mid]);
  root.instantiate();
  assert.strictEqual(mid.hasAsyncGraph, false);
  assert.strictEqual(await root.evaluate(-1, false, kEvaluationPhase), undefined);
  assert.strictEqual(root.getNamespace().r, 1);
  retained.push(mid);
  // Root and leaf should be collectable. mid is retained on purpose.
  return 2;
}

async function testReinstantiate() {
  const child = new ModuleWrap(
    'file:///re-child.mjs',
    undefined,
    'export const n = 1;',
    0,
    0,
  );
  const parent = new ModuleWrap(
    'file:///re-parent.mjs',
    undefined,
    'import { n } from "child"; export const r = n;',
    0,
    0,
  );
  parent.link([child]);
  parent.instantiate();
  parent.instantiate();
  assert.strictEqual(await parent.evaluate(-1, false, kEvaluationPhase), undefined);
  assert.strictEqual(parent.getNamespace().r, 1);
}

async function testTopLevelAwait() {
  const child = new ModuleWrap(
    'file:///tla-child.mjs',
    undefined,
    'await Promise.resolve(); export const n = 2;',
    0,
    0,
  );
  const parent = new ModuleWrap(
    'file:///tla-parent.mjs',
    undefined,
    'import { n } from "child"; export const r = n;',
    0,
    0,
  );
  parent.link([child]);
  parent.instantiate();
  assert.strictEqual(parent.hasAsyncGraph, true);
  assert.strictEqual(await parent.evaluate(-1, false, kEvaluationPhase), undefined);
  assert.strictEqual(parent.getNamespace().r, 2);
}

async function testImportAttributes() {
  const data = new ModuleWrap(
    'file:///data.json',
    undefined,
    'export default { a: 1 };',
    0,
    0,
  );
  const data2 = new ModuleWrap(
    'file:///data2.json',
    undefined,
    'export default { a: 1 };',
    0,
    0,
  );
  // Identical requests collapse to one entry. Different attributes stay
  // distinct and must still link after instantiation drops the array.
  const parent = new ModuleWrap(
    'file:///attr.mjs',
    undefined,
    `import data from 'data' with { type: 'json' };
    import data2 from 'data' with { type: 'json', extra: 'x' };
    export const v = data.a + data2.a;`,
    0,
    0,
  );
  parent.link([data, data2]);
  parent.instantiate();
  assert.strictEqual(await parent.evaluate(-1, false, kEvaluationPhase), undefined);
  assert.strictEqual(parent.getNamespace().v, 2);
}

(async () => {
  await checkIfCollectableByCounting(runIteration, ModuleWrap, 8);
  await testReinstantiate();
  await testTopLevelAwait();
  await testImportAttributes();
})().then(common.mustCall());

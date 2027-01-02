// Flags: --js-defer-import-eval

import '../common/index.mjs';
import tmpdir from '../common/tmpdir.js';

import assert from 'node:assert';
import fs from 'node:fs';

tmpdir.refresh();

globalThis.deferCacheEvalCounts = { __proto__: null };

function writeModule(name, id) {
  fs.writeFileSync(
    tmpdir.resolve(name),
    `globalThis.deferCacheEvalCounts[${JSON.stringify(id)}] = ` +
    `(globalThis.deferCacheEvalCounts[${JSON.stringify(id)}] ?? 0) + 1;\n` +
    `export const id = ${JSON.stringify(id)};\n`,
  );
  return tmpdir.fileURL(name).href;
}

const urlA = writeModule('a.mjs', 'a');
const urlB = writeModule('b.mjs', 'b');
const urlC = writeModule('c.mjs', 'c');
const urlD = writeModule('d.mjs', 'd');
fs.writeFileSync(
  tmpdir.resolve('holder.mjs'),
  'import defer * as d from "./d.mjs";\nexport { d };\n',
);
const urlHolder = tmpdir.fileURL('holder.mjs').href;

// 1. Repeated import.defer() does not evaluate until property access.
{
  const d1 = await import.defer(urlA);
  const d2 = await import.defer(urlA);
  assert.strictEqual(globalThis.deferCacheEvalCounts.a, undefined);
  assert.strictEqual(d1[Symbol.toStringTag], 'Deferred Module');
  assert.strictEqual(d2[Symbol.toStringTag], 'Deferred Module');
  assert.strictEqual(globalThis.deferCacheEvalCounts.a, undefined);
  assert.strictEqual(d1.id, 'a');
  assert.strictEqual(globalThis.deferCacheEvalCounts.a, 1);
  assert.strictEqual(d2.id, 'a');
  assert.strictEqual(globalThis.deferCacheEvalCounts.a, 1);
}

// 2. import.defer() followed by import() evaluates on eager import and caches only the eager namespace.
{
  const deferred = await import.defer(urlB);
  assert.strictEqual(globalThis.deferCacheEvalCounts.b, undefined);
  assert.strictEqual(deferred[Symbol.toStringTag], 'Deferred Module');

  const eager = await import(urlB);
  assert.strictEqual(globalThis.deferCacheEvalCounts.b, 1);
  assert.strictEqual(eager[Symbol.toStringTag], 'Module');
  assert.notStrictEqual(eager, deferred);
  assert.strictEqual(eager.id, 'b');
  assert.strictEqual(deferred.id, 'b');
  assert.strictEqual(globalThis.deferCacheEvalCounts.b, 1);

  assert.strictEqual(await import(urlB), eager);
}

// 3. import() followed by import.defer() still returns the deferred namespace and keeps eager cache intact.
{
  const eager1 = await import(urlC);
  assert.strictEqual(globalThis.deferCacheEvalCounts.c, 1);
  assert.strictEqual(eager1[Symbol.toStringTag], 'Module');

  const deferred = await import.defer(urlC);
  assert.notStrictEqual(deferred, eager1);
  assert.strictEqual(deferred[Symbol.toStringTag], 'Deferred Module');
  assert.strictEqual(deferred.id, 'c');
  assert.strictEqual(globalThis.deferCacheEvalCounts.c, 1);

  const eager2 = await import(urlC);
  assert.strictEqual(eager2, eager1);
  assert.strictEqual(eager2[Symbol.toStringTag], 'Module');
}

// 4. Cached import() of a module with static `import defer` does not evaluate its deferred dependency,
// and dynamic import() of that dependency still evaluates it.
{
  const holder1 = await import(urlHolder);
  const holder2 = await import(urlHolder);
  assert.strictEqual(holder2, holder1);
  assert.strictEqual(globalThis.deferCacheEvalCounts.d, undefined);
  assert.strictEqual(holder1.d[Symbol.toStringTag], 'Deferred Module');

  const eagerD = await import(urlD);
  assert.strictEqual(globalThis.deferCacheEvalCounts.d, 1);
  assert.strictEqual(eagerD[Symbol.toStringTag], 'Module');
  assert.notStrictEqual(eagerD, holder1.d);
  assert.strictEqual(eagerD.id, 'd');
  assert.strictEqual(await import(urlD), eagerD);
}

delete globalThis.deferCacheEvalCounts;

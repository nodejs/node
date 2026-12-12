// This tests that import() of a module whose evaluation was started by another
// module, and is still waiting for top-level await, settles only after that
// evaluation finishes.
// Refs: https://github.com/nodejs/node/issues/68148
import '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';

function load(name) {
  return import(fixtures.fileURL('es-modules', 'import-evaluating-async', name));
}

{
  const [parent, shared] = await Promise.all([
    load('parent.mjs'),
    load('shared.mjs').then((ns) => ns.default),
  ]);
  assert.strictEqual(parent.default, 'parent of shared');
  assert.strictEqual(shared, 'shared');
}

{
  const results = await Promise.allSettled([
    load('parent-rejected.mjs'),
    load('shared-rejected.mjs'),
  ]);
  for (const { status, reason } of results) {
    assert.strictEqual(status, 'rejected');
    assert.strictEqual(reason.message, 'rejected after await');
  }
}

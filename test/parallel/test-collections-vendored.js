// Flags: --experimental-collections --expose-internals --no-warnings
'use strict';

// Each node:collections/* module re-exports the implementation vendored in
// deps/collections, which must also run outside of core, as the
// @nodejs/collections package does.

require('../common');
const assert = require('node:assert');
const path = require('node:path');
const { internalBinding } = require('internal/test/binding');

const ids = internalBinding('builtins').builtinIds
  .filter((id) => id.startsWith('collections/'));
assert.ok(ids.length > 0);

for (const id of ids) {
  const name = id.slice('collections/'.length);
  const builtin = require(`node:${id}`);
  assert.strictEqual(builtin, require(`internal/deps/collections/lib/${name}`));

  const copy = require(
    path.resolve(__dirname, `../../deps/collections/lib/${name}.js`));
  assert.notStrictEqual(copy, builtin);
  assert.deepStrictEqual(Object.keys(copy), Object.keys(builtin));
}

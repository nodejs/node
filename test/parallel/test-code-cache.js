// Flags: --expose-internals
'use strict';

// This test verifies that if the binary is compiled with code cache,
// and the cache is used when built in modules are compiled.
// Otherwise, verifies that no cache is used when compiling builtins.

const common = require('../common');

if (process.config.variables.coverage) {
  common.skip('Test does not work with coverage builds');
}

const { isMainThread } = require('worker_threads');
const assert = require('assert');
const { getOptionValue } = require('internal/options');
const {
  internalBinding
} = require('internal/test/binding');
const {
  getCacheUsage,
  builtinCategories: { canBeRequired }
} = internalBinding('builtins');

for (const key of canBeRequired) {
  require(`node:${key}`);
}

// The computation has to be delayed until we have done loading modules
const {
  compiledWithoutCache,
  compiledWithCache,
  compiledInSnapshot
} = getCacheUsage();

function extractModules(list) {
  return list.filter((m) => m.startsWith('NativeModule'))
  .map((m) => m.replace('NativeModule ', ''));
}

const loadedModules = extractModules(process.moduleLoadList);

// Without a builtin code cache, modules can still come from the snapshot.
if (!process.features.cached_builtins) {
  assert(!process.config.variables.node_use_node_code_cache ||
         !getOptionValue('--node-snapshot'));

  if (isMainThread) {
    assert.deepStrictEqual(compiledWithCache, new Set());
    const usesSnapshot = process.config.variables.node_use_node_snapshot &&
      getOptionValue('--node-snapshot');
    assert.strictEqual(compiledInSnapshot.length > 0, usesSnapshot);
    for (const key of loadedModules) {
      assert(compiledWithoutCache.has(key) || compiledInSnapshot.includes(key),
             `"${key}" did not come from the snapshot or compile without cache`);
    }
  } else {
    // TODO(joyeecheung): create a list of modules whose cache can be shared
    // from the main thread to the worker thread and check that their
    // cache are hit
    assert.notDeepStrictEqual(compiledWithCache, new Set());
  }
} else {
  assert(process.config.variables.node_use_node_code_cache);

  const wrong = [];
  for (const key of loadedModules) {
    if (key.startsWith('internal/deps/v8/tools')) {
      continue;
    }
    if (!compiledWithCache.has(key) &&
      compiledInSnapshot.indexOf(key) === -1) {
      wrong.push(`"${key}" should've been compiled **with** code cache`);
    }
  }
  assert.strictEqual(wrong.length, 0, wrong.join('\n'));
}

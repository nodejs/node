'use strict';

// hardenRegExp() must not invalidate V8's RegExpSpeciesLookupChain protector: that makes every
// String.prototype.split with a RegExp separator in the process take the slow path.

require('../common');
const assert = require('assert');
const { spawnSync } = require('child_process');

const { status, stdout } = spawnSync(process.execPath, [
  '--expose-internals',
  '--trace-protector-invalidation',
  '-e',
  "require('internal/test/binding').primordials.hardenRegExp(/a/g)",
], { encoding: 'utf8' });

assert.strictEqual(status, 0);
// V8 prints the protector trace to stdout
assert.doesNotMatch(stdout, /RegExpSpeciesLookupChain/);

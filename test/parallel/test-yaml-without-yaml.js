'use strict';

const common = require('../common');
const {
  spawnSyncAndAssert,
  spawnSyncAndExitWithoutError,
} = require('../common/child_process');
const assert = require('node:assert');

spawnSyncAndExitWithoutError(process.execPath, [
  '--experimental-yaml',
  '-e',
  '',
]);

spawnSyncAndExitWithoutError(process.execPath, [
  '--no-experimental-yaml',
  '-e',
  '',
]);

spawnSyncAndAssert(process.execPath, [
  '--no-experimental-yaml',
  '-e',
  'require("node:formats/yaml")',
], {
  status: 1,
  stderr: /ERR_UNKNOWN_BUILTIN_MODULE/,
});

if (common.hasYAML) {
  assert.strictEqual(typeof process.versions.igname, 'string');

  spawnSyncAndExitWithoutError(process.execPath, [
    '--experimental-yaml',
    '-e',
    'require("node:formats/yaml")',
  ]);
} else {
  assert.strictEqual(process.versions.igname, undefined);

  spawnSyncAndExitWithoutError(process.execPath, [
    '--experimental-yaml',
    '-e',
    '',
  ]);

  spawnSyncAndAssert(process.execPath, [
    '-e',
    'require("node:formats/yaml")',
  ], {
    status: 1,
    stderr: /ERR_UNKNOWN_BUILTIN_MODULE/,
  });

  spawnSyncAndAssert(process.execPath, [
    '--experimental-yaml',
    '-e',
    'require("node:formats/yaml")',
  ], {
    status: 1,
    stderr: /ERR_NO_FORMAT_SUPPORT/,
  });
}

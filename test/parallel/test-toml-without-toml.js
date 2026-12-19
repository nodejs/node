'use strict';

const common = require('../common');
const {
  spawnSyncAndAssert,
  spawnSyncAndExitWithoutError,
} = require('../common/child_process');

spawnSyncAndExitWithoutError(process.execPath, [
  '--experimental-toml',
  '-e',
  '',
]);

spawnSyncAndExitWithoutError(process.execPath, [
  '--no-experimental-toml',
  '-e',
  '',
]);

spawnSyncAndAssert(process.execPath, [
  '--no-experimental-toml',
  '-e',
  'require("node:formats/toml")',
], {
  status: 1,
  stderr: /ERR_UNKNOWN_BUILTIN_MODULE/,
});

if (common.hasTOML) {
  spawnSyncAndExitWithoutError(process.execPath, [
    '--experimental-toml',
    '-e',
    'require("node:formats/toml")',
  ]);
} else {
  spawnSyncAndExitWithoutError(process.execPath, [
    '-e',
    '',
  ]);

  spawnSyncAndAssert(process.execPath, [
    '-e',
    'require("node:formats/toml")',
  ], {
    status: 1,
    stderr: /ERR_UNKNOWN_BUILTIN_MODULE/,
  });

  spawnSyncAndAssert(process.execPath, [
    '--experimental-toml',
    '-e',
    'require("node:formats/toml")',
  ], {
    status: 1,
    stderr: /ERR_NO_FORMAT_SUPPORT/,
  });
}

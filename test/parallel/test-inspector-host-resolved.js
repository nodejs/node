'use strict';

const common = require('../common');
const assert = require('node:assert');
const { isIP } = require('node:net');
const { spawnSyncAndExitWithoutError } = require('../common/child_process');

common.skipIfInspectorDisabled();

// Inspector host printed at start should be resolved

const { child: { stderr } } = spawnSyncAndExitWithoutError(
  process.execPath,
  ['--inspect=localhost:0', '-e', ''],
  { encoding: 'utf8' },
);

const addresses = [...stderr.matchAll(/^Debugger listening on (ws:\/\/\S+)$/gm)];
assert.ok(addresses.length > 0, `expected "Debugger listening on ws://...", got:\n${stderr}`);

for (const [, url] of addresses) {
  let { hostname } = new URL(url);

  if (hostname.startsWith('[')) {
    hostname = hostname.slice(1, -1);
  }

  assert.notStrictEqual(isIP(hostname), 0, `"${hostname}" is not an IP address`);
}

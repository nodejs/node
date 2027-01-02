'use strict';

// Refs: https://github.com/nodejs/node/issues/36403
// It should be possible to set a breakpoint in functions of internal modules
// that are deserialized from the built-in snapshot.

const common = require('../common');

common.skipIfInspectorDisabled();

if (!process.config.variables.node_use_node_snapshot)
  common.skip('the issue is specific to the built-in snapshot');

const assert = require('assert');
const { Session } = require('inspector/promises');

const session = new Session();
session.connect();

(async () => {
  let scriptId;
  session.on('Debugger.scriptParsed', ({ params }) => {
    if (params.url === 'node:internal/console/constructor')
      scriptId = params.scriptId;
  });
  await session.post('Debugger.enable');
  assert.ok(scriptId);

  const { scriptSource } =
    await session.post('Debugger.getScriptSource', { scriptId });
  const lineNumber = scriptSource.split('\n').findIndex(
    (line) => line.includes('const groupIndent = this[kGroupIndentationString]'));
  assert.notStrictEqual(lineNumber, -1);

  const { actualLocation } = await session.post('Debugger.setBreakpoint', {
    location: { scriptId, lineNumber },
  });
  assert.strictEqual(actualLocation.lineNumber, lineNumber);
})().then(common.mustCall());

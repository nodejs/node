'use strict';

// Refs: https://github.com/nodejs/node/issues/38439
// With Debugger.setPauseOnExceptions({ state: 'uncaught' }), an uncaught
// exception thrown at the top level of an ES module should pause at the throw
// statement in the ES module rather than in node:internal/modules/esm/module_job
// (or failing to pause at all).

const common = require('../common');
const assert = require('assert');

// This check should be replaced by common.skipIfInspectorDisabled()
// when moved out of the known_issues directory.
if (!process.features.inspector) {
  assert.fail('skipping as V8 inspector is disabled');
}

const fixtures = require('../common/fixtures');
const { NodeInstance } = require('../common/inspector-helper.js');

const script = fixtures.path('es-modules/throw-error.mjs');

async function testPauseOnUncaughtException(session) {
  const commands = [
    { method: 'Runtime.enable' },
    { method: 'Debugger.enable' },
    {
      method: 'Debugger.setPauseOnExceptions',
      params: { state: 'uncaught' },
    },
    {
      method: 'Debugger.setAsyncCallStackDepth',
      params: { maxDepth: 0 },
    },
    {
      method: 'Debugger.setBlackboxPatterns',
      params: { patterns: [] },
    },
    { method: 'Runtime.runIfWaitingForDebugger' },
  ];

  await session.send({ method: 'NodeRuntime.enable' });
  await session.waitForNotification('NodeRuntime.waitingForDebugger');
  await session.send(commands);
  await session.send({ method: 'NodeRuntime.disable' });

  await session.waitForBreakOnLine(0, session.scriptURL());
  await session.send({ method: 'Debugger.resume' });

  const paused = await session.waitForBreakOnLine(0, session.scriptURL());
  assert.strictEqual(paused.params.reason, 'exception');
  assert.strictEqual(paused.params.data?.uncaught, true);
}

async function runTest() {
  const child = new NodeInstance(['--inspect-brk=0'], '', script);
  const session = await child.connectInspectorSession();
  await testPauseOnUncaughtException(session);
  await session.runToCompletion();
  assert.strictEqual((await child.expectShutdown()).exitCode, 1);
}

runTest().then(common.mustCall());

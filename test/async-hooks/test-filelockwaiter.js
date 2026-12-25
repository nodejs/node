// Flags: --no-deprecation
'use strict';

// A contended fs.lock() waits through a FILELOCKWAITER resource, and its
// callback runs in that resource's async context.

const common = require('../common');
if (common.isAIX || common.isIBMi) common.skip('flock() is not available');

const assert = require('assert');
const { executionAsyncId, triggerAsyncId } = require('async_hooks');
const fs = require('fs');
const { isMainThread } = require('worker_threads');
const initHooks = require('./init-hooks');
const { checkInvocations } = require('./hook-checks');
const tmpdir = require('../common/tmpdir');

if (!isMainThread) {
  common.skip('Worker bootstrapping works differently -> different async IDs');
}

tmpdir.refresh();
const file = tmpdir.resolve('lock');
fs.writeFileSync(file, '');
const holder = fs.openSync(file, 'r+');
const waiter = fs.openSync(file, 'r+');
fs.lockSync(holder);

const hooks = initHooks();
hooks.enable();

// An uncontended lock doesn't need a waiter.
fs.lock(holder, common.mustSucceed(() => {
  assert.strictEqual(hooks.activitiesOfTypes('FILELOCKWAITER').length, 0);
  contended();
}));

function contended() {
  const callerId = executionAsyncId();
  fs.lock(waiter, common.mustSucceed(() => {
    const [activity] = hooks.activitiesOfTypes('FILELOCKWAITER');
    assert.strictEqual(executionAsyncId(), activity.uid);
    assert.strictEqual(triggerAsyncId(), callerId);
    checkInvocations(activity, { init: 1, before: 1 }, 'in the callback');
    fs.closeSync(waiter);
    fs.closeSync(holder);
  }));

  const activities = hooks.activitiesOfTypes('FILELOCKWAITER');
  assert.strictEqual(activities.length, 1);
  assert.strictEqual(activities[0].triggerAsyncId, callerId);
  checkInvocations(activities[0], { init: 1 }, 'while waiting');
  setTimeout(() => fs.unlockSync(holder), 20);
}

process.on('exit', () => {
  hooks.disable();
  hooks.sanityCheck('FILELOCKWAITER');
  const activities = hooks.activitiesOfTypes('FILELOCKWAITER');
  assert.strictEqual(activities.length, 1);
  checkInvocations(activities[0], { init: 1, before: 1, after: 1, destroy: 1 },
                   'when process exits');
});

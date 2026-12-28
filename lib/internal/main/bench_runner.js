'use strict';

const {
  ArrayPrototypeSlice,
  PromisePrototypeThen,
} = primordials;
const {
  markBootstrapComplete,
  prepareTestRunnerMainExecution,
} = require('internal/process/pre_execution');
const {
  triggerUncaughtException,
  exitCodes: { kGenericUserError },
} = internalBinding('errors');

prepareTestRunnerMainExecution();
markBootstrapComplete();

const { run } = require('internal/bench_runner/cli');
const patterns = ArrayPrototypeSlice(process.argv, 1);

PromisePrototypeThen(run(patterns), ({ success }) => {
  if (!success) process.exitCode = kGenericUserError;
}, (error) => {
  triggerUncaughtException(error, true /* fromPromise */);
});

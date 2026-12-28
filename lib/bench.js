'use strict';

const {
  ObjectAssign,
} = primordials;

const {
  after,
  afterEach,
  before,
  beforeEach,
  bench,
  suite,
} = require('internal/bench_runner/harness');
const {
  createRunner,
  run,
  runFile,
} = require('internal/bench_runner/runner');
const { doNotOptimize } = require('internal/bench_runner/benchmark');

module.exports = bench;
ObjectAssign(module.exports, {
  after,
  afterEach,
  before,
  beforeEach,
  bench,
  createRunner,
  describe: suite,
  doNotOptimize,
  run,
  runFile,
  suite,
});

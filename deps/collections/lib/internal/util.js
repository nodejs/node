'use strict';

// A subset of Node.js core's internal/util, and the clock of
// internal/perf/utils.

const {
  ObjectFreeze,
  SymbolFor,
} = require('./primordials');

const { performance } = require('node:perf_hooks');

// The symbol that util.inspect() looks up, as util.inspect.custom.
const customInspectSymbol = SymbolFor('nodejs.util.inspect.custom');

const kEmptyObject = ObjectFreeze({ __proto__: null });

// Milliseconds from an arbitrary origin, from a monotonic clock.
function now() {
  return performance.now();
}

module.exports = {
  customInspectSymbol,
  kEmptyObject,
  now,
};

'use strict';

// The implementation lives in deps/collections, vendored from
// https://github.com/jasnell/node-collections.

const { emitExperimentalWarning } = require('internal/util');

emitExperimentalWarning('node:collections/disjointset');

module.exports = require('internal/deps/collections/lib/disjointset');

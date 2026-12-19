'use strict';

// The implementation lives in deps/collections, vendored from
// https://github.com/jasnell/node-collections.

const { emitExperimentalWarning } = require('internal/util');

emitExperimentalWarning('node:collections/sortedmap');

module.exports = require('internal/deps/collections/lib/sortedmap');

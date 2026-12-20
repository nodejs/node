'use strict';

// The implementation lives in deps/logger, vendored from
// https://github.com/nodejs/logger. The default provider is shared with any
// copy of the @nodejs/logger package loaded in the same process.

const { emitExperimentalWarning } = require('internal/util');

emitExperimentalWarning('Logger');

module.exports = require('internal/deps/logger/lib/logger');

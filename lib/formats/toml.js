'use strict';

const {
  codes: {
    ERR_NO_FORMAT_SUPPORT,
  },
} = require('internal/errors');
const { emitExperimentalWarning } = require('internal/util');

if (!internalBinding('config').hasTOML) {
  throw new ERR_NO_FORMAT_SUPPORT('TOML');
}

const { parse, stringify } = require('internal/formats/toml');

emitExperimentalWarning('TOML');

module.exports = {
  parse,
  stringify,
};

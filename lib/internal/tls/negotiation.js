'use strict';

const {
  StringPrototypeTrim,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_VALUE,
  },
} = require('internal/errors');

const {
  validateString,
} = require('internal/validators');

// The process-wide default for every (D)TLS and QUIC context. It can be
// changed at runtime, so is read when each context is created.
function getDefaultEcdhCurve() {
  return require('tls').DEFAULT_ECDH_CURVE || 'auto';
}

// The option's value, or the process-wide default when it is omitted. OpenSSL
// accepts an empty list, leaving no groups and so no key exchange; only
// node:tls, for compatibility, passes allowEmpty.
function resolveGroups(groups, name, allowEmpty = false) {
  if (groups === undefined) {
    groups = getDefaultEcdhCurve();
    name = 'tls.DEFAULT_ECDH_CURVE';
  }
  validateString(groups, name);
  if (!allowEmpty && StringPrototypeTrim(groups) === '')
    throw new ERR_INVALID_ARG_VALUE(name, groups, 'must name at least one group');
  return groups;
}

module.exports = {
  resolveGroups,
};

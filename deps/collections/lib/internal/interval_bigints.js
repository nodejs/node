'use strict';

// What intervals_bigint.js needs to know about the type of the bounds of an
// interval. See interval_numbers.js.

const {
  ArrayPrototypePush,
} = require('./primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_OUT_OF_RANGE,
  },
} = require('./errors');
const {
  sortKeys,
} = require('./sort');

// Not a BigInt64Array, so that bigints can have any size, as those for IPv6
// addresses do.
const kEmptyValues = [];

// Returns a copy of an array of bounds with a larger capacity.
function growValues(values, capacity) {
  const grown = [];
  const length = values.length;
  for (let i = 0; i < capacity; i++) {
    ArrayPrototypePush(grown, i < length ? values[i] : 0n);
  }
  return grown;
}

function validateBound(value, name) {
  if (typeof value !== 'bigint') {
    throw new ERR_INVALID_ARG_TYPE(name, 'bigint', value);
  }
}

function isInteger(value) {
  return typeof value === 'bigint';
}

function validateMember(value) {
  validateBound(value, 'value');
}

function validateRange(start, end) {
  validateBound(start, 'start');
  validateBound(end, 'end');
  if (end < start) throw new ERR_OUT_OF_RANGE('end', `>= ${start}`, end);
}

function toInteger(value) {
  return value;
}

function sortValues(values, n) {
  return sortKeys(values, n, null);
}

module.exports = {
  growValues,
  isInteger,
  kEmptyValues,
  // Bigints can be compared with numbers.
  kHighest: Infinity,
  kLowest: -Infinity,
  kOne: 1n,
  kZero: 0n,
  sortValues,
  toInteger,
  validateBound,
  validateMember,
  validateRange,
};

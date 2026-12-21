'use strict';

// What intervals.js needs to know about the type of the bounds of an interval,
// for numbers. interval_bigints.js has the same exports for bigints.

const {
  Float64Array,
  NumberIsInteger,
  NumberIsNaN,
  NumberMAX_SAFE_INTEGER,
  NumberMIN_SAFE_INTEGER,
  TypedArrayPrototypeSet,
} = require('./primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
  },
} = require('./errors');
const {
  validateInteger,
} = require('./validators');
const {
  sortNumbers,
} = require('./sort');

const kEmptyValues = new Float64Array(0);

// Returns a copy of an array of bounds with a larger capacity.
function growValues(values, capacity) {
  const grown = new Float64Array(capacity);
  TypedArrayPrototypeSet(grown, values);
  return grown;
}

// Checks a bound of an interval, which does not have to be an integer.
function validateBound(value, name) {
  if (typeof value !== 'number') {
    throw new ERR_INVALID_ARG_TYPE(name, 'number', value);
  }
  if (NumberIsNaN(value)) {
    throw new ERR_INVALID_ARG_VALUE(name, value, 'must not be NaN');
  }
}

function isInteger(value) {
  return NumberIsInteger(value);
}

// Checks a member of a set, which has to leave room for the end of its range.
function validateMember(value) {
  validateInteger(value, 'value', NumberMIN_SAFE_INTEGER,
                  NumberMAX_SAFE_INTEGER - 1);
}

function validateRange(start, end) {
  validateInteger(start, 'start');
  validateInteger(end, 'end', start);
}

// Turns -0 into 0.
function toInteger(value) {
  return value + 0;
}

module.exports = {
  growValues,
  isInteger,
  kEmptyValues,
  // Every bound is at least the lowest value, and at most the highest.
  kHighest: Infinity,
  kLowest: -Infinity,
  kOne: 1,
  kZero: 0,
  sortValues: sortNumbers,
  toInteger,
  validateBound,
  validateMember,
  validateRange,
};

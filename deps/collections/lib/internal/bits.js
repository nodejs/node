'use strict';

// Helpers for the sets of integers in bitset.js.

const {
  MathClz32,
  MathImul,
} = require('./primordials');

const {
  validateInteger,
} = require('./validators');

// Members are integers from 0 to kMaxIndex, so that `index >>> 5` is the word
// and `index & 31` the bit, and every member is a uint32 value (an IPv4
// address, for example).
const kMaxIndex = 2 ** 32 - 1;

function popcount(x) {
  x -= (x >>> 1) & 0x55555555;
  x = (x & 0x33333333) + ((x >>> 2) & 0x33333333);
  x = (x + (x >>> 4)) & 0x0f0f0f0f;
  return MathImul(x, 0x01010101) >>> 24;
}

// The index of the lowest set bit of a non-zero word.
function lowestBit(x) {
  return 31 - MathClz32(x & -x);
}

function countBits(words, start, end) {
  let count = 0;
  for (let i = start; i < end; i++) count += popcount(words[i]);
  return count;
}

function isIndex(index) {
  return typeof index === 'number' && (index >>> 0) === index;
}

function validateIndex(index, name = 'index') {
  if (!isIndex(index)) validateInteger(index, name, 0, kMaxIndex);
}

function validateRange(start, end) {
  validateInteger(start, 'start', 0, kMaxIndex + 1);
  validateInteger(end, 'end', start, kMaxIndex + 1);
}

module.exports = {
  countBits,
  isIndex,
  kMaxIndex,
  lowestBit,
  popcount,
  validateIndex,
  validateRange,
};

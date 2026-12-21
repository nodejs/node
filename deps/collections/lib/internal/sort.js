'use strict';

// Stable merge sorts that return the order of the keys, as indices, rather
// than moving the keys, so that callers can put parallel arrays in that order.
// Array.prototype.sort() with a comparator that looks up the keys takes two to
// three times as long, as it can't inline the comparator.

const {
  Float64Array,
  Int32Array,
} = require('./primordials');

// Runs of this many items are sorted by insertion before they are merged.
const kRunLength = 8;

/**
 * Sorts numbers, none of which is NaN, in ascending order.
 * @param {number[]} numbers Not changed.
 * @param {number} n The number of numbers.
 * @returns {Int32Array} The indices of the numbers, in order.
 */
function sortNumbers(numbers, n) {
  // The numbers move along with their indices, so that comparisons read them
  // in sequence.
  let keys = new Float64Array(n);
  let order = new Int32Array(n);
  for (let i = 0; i < n; i++) {
    keys[i] = numbers[i];
    order[i] = i;
  }
  for (let start = 0; start < n; start += kRunLength) {
    const end = start + kRunLength < n ? start + kRunLength : n;
    for (let i = start + 1; i < end; i++) {
      const key = keys[i];
      const index = order[i];
      let j = i - 1;
      for (; j >= start && keys[j] > key; j--) {
        keys[j + 1] = keys[j];
        order[j + 1] = order[j];
      }
      keys[j + 1] = key;
      order[j + 1] = index;
    }
  }
  if (n <= kRunLength) return order;
  let otherKeys = new Float64Array(n);
  let otherOrder = new Int32Array(n);
  for (let width = kRunLength; width < n; width *= 2) {
    for (let start = 0; start < n; start += 2 * width) {
      const middle = start + width < n ? start + width : n;
      const end = middle + width < n ? middle + width : n;
      mergeNumbers(keys, order, otherKeys, otherOrder, start, middle, end);
    }
    const mergedKeys = otherKeys;
    otherKeys = keys;
    keys = mergedKeys;
    const mergedOrder = otherOrder;
    otherOrder = order;
    order = mergedOrder;
  }
  return order;
}

// Merges the runs [start, middle) and [middle, end) into the other arrays.
function mergeNumbers(keys, order, toKeys, toOrder, start, middle, end) {
  let i = start;
  let j = middle;
  let to = start;
  while (i < middle && j < end) {
    // Without a branch on the result of the comparison, which would be
    // mispredicted about half the time.
    const right = +(keys[j] < keys[i]);
    const from = i + ((j - i) & -right);
    toKeys[to] = keys[from];
    toOrder[to++] = order[from];
    j += right;
    i += 1 - right;
  }
  for (; i < middle; i++) {
    toKeys[to] = keys[i];
    toOrder[to++] = order[i];
  }
  for (; j < end; j++) {
    toKeys[to] = keys[j];
    toOrder[to++] = order[j];
  }
}

// Whether a comes before b. As for Array.prototype.sort(), a result of
// compare that is not less than zero, such as NaN, keeps their order.
function isBefore(a, b, compare) {
  return compare === null ? a < b : compare(a, b) < 0;
}

/**
 * Sorts keys in ascending order.
 * @param {any[]} keys Not changed.
 * @param {number} n The number of keys.
 * @param {Function|null} compare A comparator as for Array.prototype.sort(),
 *   or null to compare the keys with <.
 * @returns {Int32Array} The indices of the keys, in order.
 */
function sortKeys(keys, n, compare) {
  let order = new Int32Array(n);
  for (let i = 0; i < n; i++) order[i] = i;
  for (let start = 0; start < n; start += kRunLength) {
    const end = start + kRunLength < n ? start + kRunLength : n;
    for (let i = start + 1; i < end; i++) {
      const key = keys[i];
      let j = i - 1;
      for (; j >= start && isBefore(key, keys[order[j]], compare); j--) {
        order[j + 1] = order[j];
      }
      order[j + 1] = i;
    }
  }
  if (n <= kRunLength) return order;
  let other = new Int32Array(n);
  for (let width = kRunLength; width < n; width *= 2) {
    for (let start = 0; start < n; start += 2 * width) {
      const middle = start + width < n ? start + width : n;
      const end = middle + width < n ? middle + width : n;
      let i = start;
      let j = middle;
      let to = start;
      while (i < middle && j < end) {
        other[to++] = isBefore(keys[order[j]], keys[order[i]], compare) ?
          order[j++] : order[i++];
      }
      while (i < middle) other[to++] = order[i++];
      while (j < end) other[to++] = order[j++];
    }
    const merged = other;
    other = order;
    order = merged;
  }
  return order;
}

module.exports = {
  sortKeys,
  sortNumbers,
};

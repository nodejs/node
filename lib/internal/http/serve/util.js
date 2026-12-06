'use strict';

// Helpers shared by the backends and stream wrappers of the Fetch Server API.

const {
  ArrayPrototypePush,
  ArrayPrototypeSplice,
  PromiseResolve,
  PromiseWithResolvers,
  StringPrototypeCharCodeAt,
  StringPrototypeSlice,
  StringPrototypeSplit,
} = primordials;

const { isHTTPWhitespace } = require('internal/mime');

/**
 * Returns true if value is an ECMAScript Object (including functions).
 * @param {any} value
 * @returns {boolean}
 */
function isObject(value) {
  return value !== null &&
    (typeof value === 'object' || typeof value === 'function');
}

/**
 * Removes leading and trailing HTTP whitespace (Fetch Standard).
 * @param {string} value
 * @returns {string}
 */
function trimHTTPWhitespace(value) {
  let start = 0;
  let end = value.length;
  while (start < end &&
         isHTTPWhitespace(StringPrototypeCharCodeAt(value, start))) {
    start++;
  }
  while (end > start &&
         isHTTPWhitespace(StringPrototypeCharCodeAt(value, end - 1))) {
    end--;
  }
  return start === 0 && end === value.length ? value :
    StringPrototypeSlice(value, start, end);
}

/**
 * Splits a comma-separated field value into its non-empty members, with
 * HTTP whitespace trimmed.
 * @param {string} value
 * @returns {string[]}
 */
function splitList(value) {
  const result = [];
  const parts = StringPrototypeSplit(value, ',');
  for (let i = 0; i < parts.length; i++) {
    const part = trimHTTPWhitespace(parts[i]);
    if (part !== '') ArrayPrototypePush(result, part);
  }
  return result;
}

/**
 * Normalizes a socket address (Section 5.16).
 * @param {string|undefined} address
 * @param {number} port
 * @param {string} family
 * @returns {{ address: string, port: number, family: string }|undefined}
 */
function socketAddress(address, port, family) {
  if (address === undefined) return undefined;
  return { address, port, family: family === 'IPv6' ? 'IPv6' : 'IPv4' };
}

/**
 * Writes each chunk of batch to stream, waiting for 'drain' when the stream
 * stops accepting data.
 * @param {import('stream').Writable} stream
 * @param {Uint8Array[]} batch
 * @returns {Promise<void>}
 */
function writeBatch(stream, batch) {
  let ok = true;
  for (let i = 0; i < batch.length; i++) {
    ok = stream.write(batch[i]);
  }
  if (ok) return PromiseResolve();
  const { promise, resolve } = PromiseWithResolvers();
  stream.once('drain', resolve);
  return promise;
}

/**
 * Empties a list of waiting resolve functions and calls each of them.
 * @param {Function[]} waiters
 */
function wakeAll(waiters) {
  const pending = ArrayPrototypeSplice(waiters, 0);
  for (let i = 0; i < pending.length; i++) pending[i]();
}

module.exports = {
  isObject,
  socketAddress,
  splitList,
  trimHTTPWhitespace,
  writeBatch,
  wakeAll,
};

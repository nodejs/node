'use strict';

// Helpers shared by the backends and stream wrappers of the Fetch Server API.

const {
  ArrayPrototypePush,
  ArrayPrototypeSplice,
  PromiseResolve,
  PromiseWithResolvers,
  StringPrototypeCharCodeAt,
  StringPrototypeIncludes,
  StringPrototypeSlice,
  StringPrototypeSplit,
  Uint8Array,
} = primordials;

const { isHTTPWhitespace } = require('internal/mime');

let URL;

// Whether a character of a request target is kept as is by the URL parser,
// in the path and in the query. This is stricter than needed: some of the
// excluded characters are only percent-encoded in one of them.
const kVerbatimTarget = new Uint8Array(128);
for (let c = 0x21; c < 0x7f; c++) kVerbatimTarget[c] = 1;
{
  const excluded = '"#<>\\^`{|}\'';
  for (let i = 0; i < excluded.length; i++) {
    kVerbatimTarget[StringPrototypeCharCodeAt(excluded, i)] = 0;
  }
}

function isDigit(c) {
  return c >= 0x30 && c <= 0x39;
}

// Whether host[start, end) is a dotted-decimal IPv4 address that the URL
// parser serializes as is.
function isCanonicalIPv4(host, start, end) {
  let parts = 0;
  let i = start;
  while (i < end) {
    const partStart = i;
    let value = 0;
    while (i < end && isDigit(StringPrototypeCharCodeAt(host, i))) {
      value = value * 10 + StringPrototypeCharCodeAt(host, i) - 0x30;
      i++;
    }
    const length = i - partStart;
    if (length === 0 || length > 3 || value > 255 ||
        (length > 1 && StringPrototypeCharCodeAt(host, partStart) === 0x30)) {
      return false;
    }
    parts++;
    if (i === end) break;
    if (StringPrototypeCharCodeAt(host, i) !== 0x2e /* '.' */) return false;
    i++;
    if (i === end) return false;
  }
  return parts === 4;
}

// Returns the end of the host name of authority, or -1 if the URL parser
// could serialize it differently.
function verbatimHostEnd(authority) {
  const length = authority.length;
  let labelStart = 0;
  let labelNumeric = true;
  let i = 0;
  for (; i < length; i++) {
    const c = StringPrototypeCharCodeAt(authority, i);
    if (c === 0x3a /* ':' */) break;
    if (c === 0x2e /* '.' */) {
      if (i === labelStart) return -1;
      labelStart = i + 1;
      labelNumeric = true;
      continue;
    }
    if (isDigit(c)) continue;
    // Lowercase letters and '-'. A label could be a hexadecimal number, or
    // an internationalized name, which are handled by the URL parser.
    if ((c < 0x61 || c > 0x7a) && c !== 0x2d) return -1;
    if (c === 0x78 /* 'x' */ && i === labelStart + 1 &&
        StringPrototypeCharCodeAt(authority, labelStart) === 0x30) {
      return -1;
    }
    labelNumeric = false;
  }
  // An empty host, an empty last label, or a numeric last label.
  if (i === labelStart) return -1;
  if (labelNumeric && !isCanonicalIPv4(authority, 0, i)) return -1;
  if (StringPrototypeIncludes(StringPrototypeSlice(authority, 0, i), 'xn--')) {
    return -1;
  }
  return i;
}

// Whether the port that follows the host is serialized as is.
function isVerbatimPort(authority, start, defaultPort) {
  const length = authority.length;
  if (start === length) return true;
  // ':' and up to five digits, without a leading zero.
  const digits = length - start - 1;
  if (digits < 1 || digits > 5) return false;
  if (StringPrototypeCharCodeAt(authority, start + 1) === 0x30) return false;
  let port = 0;
  for (let i = start + 1; i < length; i++) {
    const c = StringPrototypeCharCodeAt(authority, i);
    if (!isDigit(c)) return false;
    port = port * 10 + c - 0x30;
  }
  return port <= 65535 && port !== defaultPort;
}

// Whether an origin-form request target is serialized as is.
function isVerbatimTarget(target) {
  const length = target.length;
  if (length === 0 || StringPrototypeCharCodeAt(target, 0) !== 0x2f) {
    return false;
  }
  let segmentStart = 1;
  let inQuery = false;
  for (let i = 1; i <= length; i++) {
    const c = i < length ? StringPrototypeCharCodeAt(target, i) : -1;
    if (c !== -1 && (c >= 128 || kVerbatimTarget[c] === 0)) return false;
    if (inQuery) continue;
    if (c === 0x25 /* '%' */) {
      // A percent-encoded '.' can form a dot segment.
      const next = StringPrototypeCharCodeAt(target, i + 1);
      const after = StringPrototypeCharCodeAt(target, i + 2) | 0x20;
      if (next === 0x32 && after === 0x65) return false;
    } else if (c === 0x2f /* '/' */ || c === 0x3f /* '?' */ || c === -1) {
      // A '.' or '..' segment is removed.
      const segment = i - segmentStart;
      if ((segment === 1 || segment === 2) &&
          StringPrototypeCharCodeAt(target, segmentStart) === 0x2e &&
          (segment === 1 ||
           StringPrototypeCharCodeAt(target, segmentStart + 1) === 0x2e)) {
        return false;
      }
      segmentStart = i + 1;
      if (c === 0x3f) inQuery = true;
    }
  }
  return true;
}

/**
 * Returns the URL of a request, as serialized by the URL parser.
 * Throws if the URL is not valid.
 * @param {'http'|'https'} scheme
 * @param {string} authority The host and the optional port.
 * @param {string} target An origin-form request target.
 * @returns {string}
 */
function requestUrl(scheme, authority, target) {
  const hostEnd = verbatimHostEnd(authority);
  // Most URLs are serialized as they are received, without parsing them.
  if (hostEnd !== -1 &&
      isVerbatimPort(authority, hostEnd, scheme === 'https' ? 443 : 80) &&
      isVerbatimTarget(target)) {
    return `${scheme}://${authority}${target}`;
  }
  URL ??= require('internal/url').URL;
  return new URL(`${scheme}://${authority}${target}`).href;
}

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
  requestUrl,
  socketAddress,
  splitList,
  trimHTTPWhitespace,
  writeBatch,
  wakeAll,
};

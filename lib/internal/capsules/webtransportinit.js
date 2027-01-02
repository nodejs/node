'use strict';

const {
  ArrayPrototypeJoin,
  ArrayPrototypePush,
  BigInt,
  StringPrototypeIndexOf,
  StringPrototypeSlice,
  StringPrototypeSplit,
  StringPrototypeTrim,
} = primordials;

// === SHARED CAPSULE CODE ===

/**
 * Parses a non-negative integer string using standard JS `BigInt`.
 * @param {string} raw
 * @returns {bigint | undefined}
 */
function parseNonNegInt(raw) {
  if (raw.length === 0) return undefined;
  try {
    const value = BigInt(raw);
    return value >= 0n ? value : undefined;
  } catch {
    return undefined;
  }
}

/**
 * @typedef {object} WebTransportInitParams
 * @property {bigint} [u] Initial max unidirectional streams the recipient may open.
 * @property {bigint} [bl] Initial max bidirectional streams the sender may open.
 * @property {bigint} [br] Initial max bidirectional streams the recipient may open.
 */

/**
 * Parse a `WebTransport-Init` HTTP header field per
 * draft-ietf-webtrans-http2-16 Section 4.3.2 (relaxed dictionary parsing).
 * Returns `{ value: WebTransportInitParams }` on success or `{ error: string }`
 * if a known key (`u`, `bl`, `br`) has an invalid non-integer value.
 * @param {string | string[] | undefined} rawHeader
 * @returns {{ value: WebTransportInitParams, error?: undefined } | { error: string, value?: undefined }}
 */
function parseWebTransportInit(rawHeader) {
  /** @type {WebTransportInitParams} */
  const result = /** @type {any} */ ({ __proto__: null });
  if (typeof rawHeader === 'undefined') {
    return { value: result };
  }
  const combined =
    typeof rawHeader === 'string' ?
      rawHeader :
      ArrayPrototypeJoin(rawHeader, ', ');
  const members = StringPrototypeSplit(combined, ',');
  for (let i = 0; i < members.length; i++) {
    const keyVal = StringPrototypeTrim(
      StringPrototypeSplit(members[i], ';')[0],
    );
    if (keyVal === '') continue;
    const eqIdx = StringPrototypeIndexOf(keyVal, '=');
    if (eqIdx === -1) continue;
    const key = StringPrototypeTrim(StringPrototypeSlice(keyVal, 0, eqIdx));
    if (key !== 'u' && key !== 'bl' && key !== 'br') continue;
    const rawValue = StringPrototypeTrim(
      StringPrototypeSlice(keyVal, eqIdx + 1),
    );
    const parsed = parseNonNegInt(rawValue);
    if (typeof parsed === 'undefined') {
      return {
        error: `WebTransport-Init key "${key}" has invalid integer value "${rawValue}"`,
      };
    }
    if (key === 'u') result.u = parsed;
    else if (key === 'bl') result.bl = parsed;
    else if (key === 'br') result.br = parsed;
  }
  return { value: result };
}

/**
 * Create a `WebTransport-Init` header value (RFC 8941 Dictionary) per
 * draft-ietf-webtrans-http2-16 Section 4.3.2.
 * @param {object} params
 * @param {bigint | number} [params.initialUnidirectionalStreams]
 *   Initial max unidirectional streams the recipient may open (`u`).
 * @param {bigint | number} [params.initialBidirectionalLocalStreams]
 *   Initial max bidirectional streams the sender may open (`bl`).
 * @param {bigint | number} [params.initialBidirectionalRemoteStreams]
 *   Initial max bidirectional streams the recipient may open (`br`).
 * @returns {string}
 */
function createWebTransportInit({
  initialUnidirectionalStreams,
  initialBidirectionalLocalStreams,
  initialBidirectionalRemoteStreams,
}) {
  /** @type {string[]} */
  const parts = [];
  if (typeof initialUnidirectionalStreams !== 'undefined') {
    ArrayPrototypePush(parts, `u=${BigInt(initialUnidirectionalStreams)}`);
  }
  if (typeof initialBidirectionalLocalStreams !== 'undefined') {
    ArrayPrototypePush(parts, `bl=${BigInt(initialBidirectionalLocalStreams)}`);
  }
  if (typeof initialBidirectionalRemoteStreams !== 'undefined') {
    ArrayPrototypePush(parts, `br=${BigInt(initialBidirectionalRemoteStreams)}`);
  }
  return ArrayPrototypeJoin(parts, ', ');
}

module.exports = {
  parseWebTransportInit,
  createWebTransportInit,
};

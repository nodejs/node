'use strict';

const {
  ObjectAssign,
} = primordials;

const { debuglog: debug } = require('internal/util/debuglog');

// === SHARED WEBTRANSPORT COMMON CODE ===

/**
 * @typedef {((formatter: any, ...args: any[]) => void) & {
 *   error: (formatter: any, ...args: any[]) => void,
 *   trace: (formatter: any, ...args: any[]) => void
 * }} Logger
 */

/**
 * @param {string} name
 * @returns {Logger}
 */
function logger(name) {
  const dtrace = !!(typeof process === 'undefined' || process.env.DEBUG_TRACE);
  return ObjectAssign(debug(name), {
    error: debug(`${name}:error`),
    trace: dtrace ? debug(`${name}:trace`) : () => {},
  });
}

module.exports = {
  logger,
};

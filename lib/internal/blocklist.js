'use strict';

const {
  ArrayIsArray,
  ArrayPrototypePush,
  Boolean,
  JSONParse,
  NumberIsNaN,
  NumberParseInt,
  ObjectFreeze,
  ObjectSetPrototypeOf,
  RegExpPrototypeExec,
  StringPrototypeIncludes,
  StringPrototypeLastIndexOf,
  StringPrototypeSlice,
  StringPrototypeToLowerCase,
  StringPrototypeTrim,
  Symbol,
} = primordials;

const {
  BlockList: BlockListHandle,
  AF_INET,
  AF_INET6,
  kAddressRule,
  kRangeRule,
  kSubnetRule,
} = internalBinding('block_list');

const {
  customInspectSymbol: kInspect,
} = require('internal/util');

const {
  SocketAddress,
  kHandle: kSocketAddressHandle,
} = require('internal/socketaddress');

const {
  markTransferMode,
  kClone,
  kDeserialize,
} = require('internal/worker/js_transferable');

const { inspect } = require('internal/util/inspect');

const kHandle = Symbol('kHandle');
const { owner_symbol } = internalBinding('symbols');

const {
  ERR_INVALID_ARG_VALUE,
  ERR_INVALID_ARG_TYPE,
} = require('internal/errors').codes;

const { isUint8Array } = require('internal/util/types');
const { validateArray, validateInt32, validateString } = require('internal/validators');

function validatePrefix(prefix, family) {
  validateInt32(prefix, 'prefix', 0, family === AF_INET ? 32 : 128);
}

function parseFamily(family) {
  switch (StringPrototypeToLowerCase(family)) {
    case 'ipv4':
      return AF_INET;
    case 'ipv6':
      return AF_INET6;
    default:
      throw new ERR_INVALID_ARG_VALUE('family', family, "must be 'ipv4' or 'ipv6'");
  }
}

function validateFamily(family) {
  validateString(family, 'family');
  return parseFamily(family);
}

// Returns an address in the form that the addRules() method of the handle takes.
// Strings are passed as they are, because it is much faster to parse them there
// than to create a SocketAddress for each.
function toRuleAddress(address, name) {
  if (SocketAddress.isSocketAddress(address))
    return address[kSocketAddressHandle];
  validateString(address, name);
  return address;
}

// Throws the error for a rule that addRules() did not accept, because an address
// is not valid or because a range starts after its end.
function throwInvalidRule(family, start, end, rule) {
  // The constructor throws if the address is not valid.
  if (!SocketAddress.isSocketAddress(start))
    start = new SocketAddress({ address: start, family });
  if (!SocketAddress.isSocketAddress(end))
    end = new SocketAddress({ address: end, family });
  if (rule !== undefined)
    throw new ERR_INVALID_ARG_VALUE('data', rule, 'contains a range that starts after its end');
  throw new ERR_INVALID_ARG_VALUE('start', start, 'must come before end');
}

function parseCIDR(cidr) {
  validateString(cidr, 'cidr');
  const slash = StringPrototypeLastIndexOf(cidr, '/');
  if (slash === -1) {
    throw new ERR_INVALID_ARG_VALUE('cidr', cidr, 'must contain a prefix length (e.g. "10.0.0.0/8")');
  }
  const address = StringPrototypeSlice(cidr, 0, slash);
  const prefixStr = StringPrototypeSlice(cidr, slash + 1);
  const prefix = NumberParseInt(prefixStr, 10);
  if (NumberIsNaN(prefix) || `${prefix}` !== prefixStr) {
    throw new ERR_INVALID_ARG_VALUE('cidr', cidr, 'prefix length must be a valid integer');
  }
  const family = StringPrototypeIncludes(address, ':') ? 'ipv6' : 'ipv4';
  return { address, prefix, family };
}

// A rule in the format of blockList.rules. IPv6 addresses can be compressed, and
// can end with an IPv4 address in dotted decimal notation. Examples:
//   'Address: IPv4 10.0.0.5'
//   'Subnet: IPv6 2001:db8:1234::/48'
//   'Range: IPv6 ::ffff:192.0.2.1-::ffff:192.0.2.9'
const kRule =
  /^(?:(address): (ipv[46]) ([\da-f:.]+)|(subnet): (ipv[46]) ([\da-f:.]+)\/(\d{1,3})|(range): (ipv[46]) ([\da-f:.]+)-([\da-f:.]+))$/i;

// Text that was probably meant to be a rule.
const kLooksLikeRule = /(?:address|subnet|range):|ipv[46]/i;

/**
 * Parses one of the strings of blockList.rules. Returns undefined for a string
 * that does not look like a rule. Throws for one that does but is malformed,
 * because the address that it was meant to block would not be blocked.
 * @param {string} rule
 * @returns {{
 *   type: number,
 *   family: string,
 *   address: string,
 *   prefix?: number,
 *   end?: string,
 * }|undefined}
 */
function parseRule(rule) {
  const match = RegExpPrototypeExec(kRule, StringPrototypeTrim(rule));
  if (match === null) {
    if (RegExpPrototypeExec(kLooksLikeRule, rule) === null)
      return undefined;
    throw new ERR_INVALID_ARG_VALUE('data', rule, 'contains a malformed rule');
  }
  if (match[1] !== undefined)
    return { type: kAddressRule, family: match[2], address: match[3] };
  if (match[4] !== undefined) {
    return {
      type: kSubnetRule,
      family: match[5],
      address: match[6],
      prefix: NumberParseInt(match[7], 10),
    };
  }
  return { type: kRangeRule, family: match[9], address: match[10], end: match[11] };
}

class BlockList {
  constructor() {
    markTransferMode(this, true, false);
    this[kHandle] = new BlockListHandle();
    this[kHandle][owner_symbol] = this;
  }

  /**
   * Returns true if the value is a BlockList
   * @param {any} value
   * @returns {boolean}
   */
  static isBlockList(value) {
    return value?.[kHandle] !== undefined;
  }

  static PRIVATE_RANGES = ObjectFreeze([
    // RFC 1918 - Private IPv4
    '10.0.0.0/8',
    '172.16.0.0/12',
    '192.168.0.0/16',
    // "This" network / IPv4 unspecified (often treated as localhost alias)
    '0.0.0.0/8',
    // Loopback
    '127.0.0.0/8',
    '::1/128',
    // IPv6 unspecified
    '::/128',
    // Link-local
    '169.254.0.0/16',
    'fe80::/10',
    // Unique local (ULA)
    'fc00::/7',
    // RFC 8215 - NAT64 prefix for local use
    '64:ff9b:1::/48',
    // RFC 4291 - IPv4-compatible IPv6 (deprecated)
    '::/96',
    // RFC 6052 - The non-routable IPv4 ranges of this list, as embedded in the
    // NAT64 prefix. The whole prefix is not listed because IPv6-only networks
    // use it to reach public IPv4 addresses.
    '64:ff9b::0.0.0.0/104',
    '64:ff9b::10.0.0.0/104',
    '64:ff9b::100.64.0.0/106',
    '64:ff9b::127.0.0.0/104',
    '64:ff9b::169.254.0.0/112',
    '64:ff9b::172.16.0.0/108',
    '64:ff9b::192.0.0.0/120',
    '64:ff9b::192.168.0.0/112',
    '64:ff9b::198.18.0.0/111',
    '64:ff9b::240.0.0.0/100',
    // RFC 3056 - The same IPv4 ranges, as embedded in 6to4 addresses
    '2002::/24',
    '2002:a00::/24',
    '2002:6440::/26',
    '2002:7f00::/24',
    '2002:a9fe::/32',
    '2002:ac10::/28',
    '2002:c000::/40',
    '2002:c0a8::/32',
    '2002:c612::/31',
    '2002:f000::/20',
    // RFC 6890 - IETF protocol assignments
    '192.0.0.0/24',
    // RFC 1112 - Reserved for future use
    '240.0.0.0/4',
    // RFC 6598 - Shared Address Space / Carrier-Grade NAT
    '100.64.0.0/10',
    // RFC 2544 - Benchmarking Methodology (commonly non-routable lab space)
    '198.18.0.0/15',
  ]);

  [kInspect](depth, options) {
    if (depth < 0)
      return this;

    const opts = {
      ...options,
      depth: options.depth == null ? null : options.depth - 1,
    };

    return `BlockList ${inspect({
      rules: this.rules,
    }, opts)}`;
  }

  /**
   * @param {string|SocketAddress} address
   * @param {string} [family]
   */
  addAddress(address, family = 'ipv4') {
    const first = toRuleAddress(address, 'address');
    const type = typeof first === 'string' ? validateFamily(family) : AF_INET;
    if (this[kHandle].addRules([kAddressRule, type, first, undefined]) !== -1)
      throwInvalidRule(family, address);
  }

  /**
   *
   * @param {(string|SocketAddress)[]} addresses
   * @param {string} [family]
   */
  addAddresses(addresses, family = 'ipv4') {
    validateArray(addresses, 'addresses');
    validateString(family, 'family');
    let type;
    const elements = [];
    for (let i = 0; i < addresses.length; i++) {
      const address = addresses[i];
      let first;
      if (typeof address === 'string') {
        type ??= validateFamily(family);
        first = address;
      } else {
        first = toRuleAddress(address, `addresses[${i}]`);
      }
      ArrayPrototypePush(elements, kAddressRule, type ?? AF_INET, first, undefined);
    }
    const invalid = this[kHandle].addRules(elements);
    if (invalid !== -1)
      throwInvalidRule(family, addresses[invalid]);
  }

  /**
   * @param {string|SocketAddress} start
   * @param {string|SocketAddress} end
   * @param {string} [family]
   */
  addRange(start, end, family = 'ipv4') {
    const first = toRuleAddress(start, 'start');
    const last = toRuleAddress(end, 'end');
    const type = typeof first === 'string' || typeof last === 'string' ?
      validateFamily(family) : AF_INET;
    if (this[kHandle].addRules([kRangeRule, type, first, last]) !== -1)
      throwInvalidRule(family, start, end);
  }

  /**
   * @param {string|SocketAddress} network
   * @param {number} prefix
   * @param {string} [family]
   */
  addSubnet(network, prefix, family = 'ipv4') {
    const first = toRuleAddress(network, 'network');
    let type = AF_INET;
    if (typeof first === 'string') {
      type = validateFamily(family);
      validatePrefix(prefix, type);
    } else {
      validatePrefix(prefix, network.family === 'ipv4' ? AF_INET : AF_INET6);
    }
    // Coerce -0 to +0.
    prefix += 0;
    if (this[kHandle].addRules([kSubnetRule, type, first, prefix]) !== -1)
      throwInvalidRule(family, network);
  }

  /**
   * @param {string} cidr
   */
  addCIDR(cidr) {
    const { address, prefix, family } = parseCIDR(cidr);
    this.addSubnet(address, prefix, family);
  }

  /**
   * @param {string[]} cidrs
   */
  addCIDRs(cidrs) {
    validateArray(cidrs, 'cidrs');
    const elements = [];
    for (let i = 0; i < cidrs.length; i++) {
      validateString(cidrs[i], `cidrs[${i}]`);
      const { address, prefix, family } = parseCIDR(cidrs[i]);
      const type = parseFamily(family);
      validatePrefix(prefix, type);
      ArrayPrototypePush(elements, kSubnetRule, type, address, prefix);
    }
    const invalid = this[kHandle].addRules(elements);
    if (invalid !== -1) {
      const { address, family } = parseCIDR(cidrs[invalid]);
      throwInvalidRule(family, address);
    }
  }

  /**
   * @param {string|SocketAddress} address
   * @param {string} [family]
   */
  removeAddress(address, family = 'ipv4') {
    if (!SocketAddress.isSocketAddress(address)) {
      validateString(address, 'address');
      validateString(family, 'family');
      address = new SocketAddress({
        address,
        family,
      });
    }
    this[kHandle].removeAddress(address[kSocketAddressHandle]);
  }

  /**
   * @param {string|SocketAddress} start
   * @param {string|SocketAddress} end
   * @param {string} [family]
   */
  removeRange(start, end, family = 'ipv4') {
    if (!SocketAddress.isSocketAddress(start)) {
      validateString(start, 'start');
      validateString(family, 'family');
      start = new SocketAddress({
        address: start,
        family,
      });
    }
    if (!SocketAddress.isSocketAddress(end)) {
      validateString(end, 'end');
      validateString(family, 'family');
      end = new SocketAddress({
        address: end,
        family,
      });
    }
    this[kHandle].removeRange(
      start[kSocketAddressHandle],
      end[kSocketAddressHandle]);
  }

  /**
   * @param {string|SocketAddress} network
   * @param {number} prefix
   * @param {string} [family]
   */
  removeSubnet(network, prefix, family = 'ipv4') {
    if (!SocketAddress.isSocketAddress(network)) {
      validateString(network, 'network');
      validateString(family, 'family');
      network = new SocketAddress({
        address: network,
        family,
      });
    }
    validatePrefix(prefix, network.family === 'ipv4' ? AF_INET : AF_INET6);
    prefix += 0;
    this[kHandle].removeSubnet(network[kSocketAddressHandle], prefix);
  }

  /**
   * @param {string} cidr
   */
  removeCIDR(cidr) {
    const { address, prefix, family } = parseCIDR(cidr);
    this.removeSubnet(address, prefix, family);
  }

  /**
   * @param {string|SocketAddress} address
   * @param {string} [family]
   * @returns {boolean}
   */
  check(address, family = 'ipv4') {
    if (!SocketAddress.isSocketAddress(address)) {
      validateString(address, 'address');
      validateString(family, 'family');
      // Fast path: pass the string directly to C++ which does
      // inet_pton + Apply() without allocating a JS SocketAddress wrapper.
      // The documented values are 'ipv4' / 'ipv6' (and the IPvX aliases).
      // Avoid toLowerCase on that hot path.
      let af;
      if (family === 'ipv4' || family === 'IPv4') {
        af = AF_INET;
      } else if (family === 'ipv6' || family === 'IPv6') {
        af = AF_INET6;
      } else {
        af = parseFamily(family);
      }
      return this[kHandle].checkString(address, af);
    }
    return Boolean(this[kHandle].check(address[kSocketAddressHandle]));
  }

  /**
   * Removes all rules from the block list.
   */
  clear() {
    this[kHandle].clear();
  }

  toJSON() {
    return this.rules;
  }

  fromJSON(data) {
    // The data argument must be a string, or an array of strings that
    // is JSON parseable.
    if (ArrayIsArray(data)) {
      for (const n of data) {
        if (typeof n !== 'string') {
          throw new ERR_INVALID_ARG_TYPE('data', ['string', 'string[]'], data);
        }
      }
    } else if (typeof data !== 'string') {
      throw new ERR_INVALID_ARG_TYPE('data', ['string', 'string[]'], data);
    } else {
      data = JSONParse(data);
      if (!ArrayIsArray(data)) {
        throw new ERR_INVALID_ARG_TYPE('data', ['string', 'string[]'], data);
      }
      for (const n of data) {
        if (typeof n !== 'string') {
          throw new ERR_INVALID_ARG_TYPE('data', ['string', 'string[]'], data);
        }
      }
    }

    const elements = [];
    // For each rule in elements, its index in data.
    const indexes = [];
    for (let i = 0; i < data.length; i++) {
      const rule = parseRule(data[i]);
      if (rule === undefined) continue;
      const { type, address, prefix, end } = rule;
      const family = parseFamily(rule.family);
      if (type === kSubnetRule)
        validatePrefix(prefix, family);
      ArrayPrototypePush(elements, type, family, address, prefix ?? end);
      ArrayPrototypePush(indexes, i);
    }
    const invalid = this[kHandle].addRules(elements);
    if (invalid !== -1) {
      const rule = data[indexes[invalid]];
      const { family, address, end } = parseRule(rule);
      throwInvalidRule(family, address, end, rule);
    }
  }

  /**
   * Encodes the rules as CBOR.
   * @returns {Uint8Array}
   */
  export() {
    return this[kHandle].export();
  }

  /**
   * Adds the rules in data that was returned by export().
   * @param {Uint8Array} data
   */
  import(data) {
    if (!isUint8Array(data))
      throw new ERR_INVALID_ARG_TYPE('data', 'Uint8Array', data);
    this[kHandle].import(data);
  }

  get rules() {
    return this[kHandle].getRules();
  }

  get size() {
    return this[kHandle].getSize();
  }

  [kClone]() {
    const handle = this[kHandle];
    return {
      data: { handle },
      deserializeInfo: 'internal/blocklist:InternalBlockList',
    };
  }

  [kDeserialize]({ handle }) {
    this[kHandle] = handle;
    this[kHandle][owner_symbol] = this;
  }
}

class InternalBlockList {
  constructor(handle) {
    markTransferMode(this, true, false);
    this[kHandle] = handle;
    if (handle !== undefined)
      handle[owner_symbol] = this;
  }
}

InternalBlockList.prototype.constructor = BlockList.prototype.constructor;
ObjectSetPrototypeOf(InternalBlockList.prototype, BlockList.prototype);

module.exports = {
  BlockList,
  InternalBlockList,
  kHandle,
};

// Flags: --allow-natives-syntax --expose-internals --no-warnings
'use strict';

// The Fast API version of checkString() must agree with the regular one for
// IPv6 strings whose address part is 40 chars or longer and that carry a
// long zone.

const common = require('../common');
const assert = require('node:assert');
const { BlockList } = require('node:net');
const { internalBinding } = require('internal/test/binding');
const { kHandle } = require('internal/blocklist');
const { AF_INET, AF_INET6 } = internalBinding('block_list');

const blockList = new BlockList();
blockList.addSubnet('127.0.0.0', 8);
// Both readings of the third case below: the full address, and the one left
// when libuv (before 1.53) truncates it to 39 chars.
blockList.addAddress('2001:0db8:0000:0000:0000:0000:192.0.2.10', 'ipv6');
blockList.addAddress('2001:0db8:0000:0000:0000:0000:192.0.2.1', 'ipv6');
blockList.addAddress('fe80::1', 'ipv6');
const handle = blockList[kHandle];

const zone = `%${'z'.repeat(200)}`;
// The Fast API only takes flat one-byte strings.
function flatten(address) {
  return Buffer.from(address, 'latin1').toString('latin1');
}

const cases = [
  // Before libuv 1.53 this is truncated to ...:127.0.0.1; later it is kept.
  `0000:0000:0000:0000:0000:ffff:127.0.0.100${zone}`,
  `0000:0000:0000:0000:0000:ffff:127.0.0.10${zone}`,
  `2001:0db8:0000:0000:0000:0000:192.0.2.10${zone}`,
  `0000:0000:0000:0000:0000:ffff:10.0.0.100${zone}`,
  `${'x'.repeat(50)}${zone}`,
  `fe80::1${zone}`,
  'x'.repeat(200),
].map(flatten);
const ipv4 = flatten(`127.0.0.1${zone}`);

function checkString(address, family) {
  return handle.checkString(address, family);
}

eval('%PrepareFunctionForOptimization(checkString)');
const expected = cases.map((address) => checkString(address, AF_INET6));
assert.strictEqual(checkString(ipv4, AF_INET), false);
assert.strictEqual(expected[0], true);
assert.strictEqual(expected[1], true);
assert.strictEqual(expected[2], true);
assert.strictEqual(expected[5], true);

eval('%OptimizeFunctionOnNextCall(checkString)');
for (let i = 0; i < cases.length; i++) {
  assert.strictEqual(checkString(cases[i], AF_INET6), expected[i], cases[i]);
}
assert.strictEqual(checkString(ipv4, AF_INET), false);

if (common.isDebug) {
  const { getV8FastApiCallCount } = internalBinding('debug');
  assert.strictEqual(getV8FastApiCallCount('blocklist.checkString'),
                     cases.length + 1);
}

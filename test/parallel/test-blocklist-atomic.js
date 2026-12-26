'use strict';

require('../common');

// Tests that the methods of net.BlockList that add several rules add none of
// them if one is not valid.

const assert = require('assert');
const { BlockList } = require('net');

const blockList = new BlockList();
blockList.addAddress('1.1.1.1');

for (const [cidr, code] of [
  ['10.0.0.0', 'ERR_INVALID_ARG_VALUE'],
  ['10.0.0/8', 'ERR_INVALID_ADDRESS'],
  ['10.0.0.0/33', 'ERR_OUT_OF_RANGE'],
  ['10.0.0.0/-1', 'ERR_OUT_OF_RANGE'],
  ['2001:db8::/129', 'ERR_OUT_OF_RANGE'],
  ['2001:db8:::/32', 'ERR_INVALID_ADDRESS'],
  [1, 'ERR_INVALID_ARG_TYPE'],
]) {
  assert.throws(() => blockList.addCIDRs(['192.168.0.0/16', cidr, '2.2.2.2/32']),
                { code });
}

for (const [address, code] of [
  ['3.3.3', 'ERR_INVALID_ADDRESS'],
  ['::1', 'ERR_INVALID_ADDRESS'],
  [1, 'ERR_INVALID_ARG_TYPE'],
]) {
  assert.throws(() => blockList.addAddresses(['192.168.0.1', address, '2.2.2.2'], 'ipv4'),
                { code });
}

for (const [rule, code] of [
  ['Address: IPv4 3.3.3', 'ERR_INVALID_ADDRESS'],
  ['Address: IPv4 ::1', 'ERR_INVALID_ADDRESS'],
  ['Subnet: IPv4 10.0.0.0/33', 'ERR_OUT_OF_RANGE'],
  ['Subnet: IPv6 2001:db8::/129', 'ERR_OUT_OF_RANGE'],
  ['Range: IPv4 10.0.0.1-10.0.0', 'ERR_INVALID_ADDRESS'],
  ['Range: IPv4 10.0.0.2-10.0.0.1', 'ERR_INVALID_ARG_VALUE'],
]) {
  const data = ['Subnet: IPv4 192.168.0.0/16', 'ignored', rule,
                'Address: IPv4 2.2.2.2'];
  assert.throws(() => blockList.fromJSON(data), { code });
}

// The message names the rule that is not valid.
assert.throws(
  () => blockList.fromJSON(['ignored', 'Range: IPv4 10.0.0.2-10.0.0.1']),
  { message: /'Range: IPv4 10\.0\.0\.2-10\.0\.0\.1'/ });

assert.deepStrictEqual(blockList.rules, ['Address: IPv4 1.1.1.1']);
assert.strictEqual(blockList.check('192.168.0.1'), false);

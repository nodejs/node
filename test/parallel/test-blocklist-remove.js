'use strict';

require('../common');

// Tests what the methods of net.BlockList that remove rules return, and the
// ones that remove several rules.

const assert = require('assert');
const { BlockList, SocketAddress } = require('net');

{
  const blockList = new BlockList();
  blockList.addAddress('1.1.1.1');
  blockList.addRange('2.2.2.2', '2.2.2.9');
  blockList.addSubnet('3.3.3.0', 24);
  blockList.addCIDR('2001:db8::/32');

  // None of these are rules, although some of the addresses are blocked.
  assert.strictEqual(blockList.removeAddress('2.2.2.2'), false);
  assert.strictEqual(blockList.removeRange('2.2.2.2', '2.2.2.3'), false);
  assert.strictEqual(blockList.removeRange('2.2.2.9', '2.2.2.2'), false);
  assert.strictEqual(blockList.removeSubnet('3.3.3.0', 25), false);
  assert.strictEqual(blockList.removeCIDR('2001:db8::/33'), false);
  assert.strictEqual(blockList.size, 4);

  assert.strictEqual(blockList.removeAddress('::ffff:1.1.1.1', 'ipv6'), true);
  assert.strictEqual(blockList.removeAddress('1.1.1.1'), false);
  assert.strictEqual(blockList.removeRange('2.2.2.2', '2.2.2.9'), true);
  assert.strictEqual(blockList.removeRange('2.2.2.2', '2.2.2.9'), false);
  assert.strictEqual(blockList.removeSubnet('3.3.3.3', 24), true);
  assert.strictEqual(blockList.removeSubnet('3.3.3.3', 24), false);
  assert.strictEqual(blockList.removeCIDR('2001:db8::/32'), true);
  assert.strictEqual(blockList.removeCIDR('2001:db8::/32'), false);
  assert.strictEqual(blockList.size, 0);
}

{
  const blockList = new BlockList();
  blockList.addAddresses(['1.1.1.1', '2.2.2.2', '3.3.3.3']);
  assert.strictEqual(blockList.removeAddresses([]), 0);
  assert.strictEqual(blockList.removeAddresses([
    '1.1.1.1',
    new SocketAddress({ address: '2.2.2.2', port: 80 }),
    '1.1.1.1',
    '4.4.4.4',
  ]), 2);
  assert.deepStrictEqual(blockList.rules, ['Address: IPv4 3.3.3.3']);
}

{
  const blockList = new BlockList();
  blockList.addCIDRs(BlockList.PRIVATE_RANGES);
  blockList.addCIDR('8.8.8.0/24');
  assert.strictEqual(blockList.removeCIDRs([]), 0);
  assert.strictEqual(blockList.removeCIDRs([...BlockList.PRIVATE_RANGES, '9.9.9.0/24']),
                     BlockList.PRIVATE_RANGES.length);
  assert.deepStrictEqual(blockList.rules, ['Subnet: IPv4 8.8.8.0/24']);
}

// Nothing is removed if one of the rules is not valid.
{
  const blockList = new BlockList();
  blockList.addAddress('1.1.1.1');
  blockList.addCIDR('10.0.0.0/8');
  const invalidAddress = { code: 'ERR_INVALID_ADDRESS' };
  const invalidType = { code: 'ERR_INVALID_ARG_TYPE' };

  assert.throws(() => blockList.removeAddress('1.1.1'), invalidAddress);
  assert.throws(() => blockList.removeRange('1.1.1', '1.1.1.1'), invalidAddress);
  assert.throws(() => blockList.removeRange('1.1.1.1', '1.1.1'), invalidAddress);
  assert.throws(() => blockList.removeSubnet('10.0.0', 8), invalidAddress);
  assert.throws(() => blockList.removeAddress('1.1.1.1', 'ipv5'),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => blockList.removeAddresses(['1.1.1.1', '1.1.1']), invalidAddress);
  assert.throws(() => blockList.removeAddresses(['1.1.1.1', 1]), invalidType);
  assert.throws(() => blockList.removeAddresses('1.1.1.1'), invalidType);
  assert.throws(() => blockList.removeCIDRs(['10.0.0.0/8', '10.0.0/8']), invalidAddress);
  assert.throws(() => blockList.removeCIDRs(['10.0.0.0/8', '10.0.0.0/33']),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => blockList.removeCIDRs(['10.0.0.0/8', 1]), invalidType);
  assert.throws(() => blockList.removeCIDRs('10.0.0.0/8'), invalidType);
  assert.strictEqual(blockList.size, 2);
}

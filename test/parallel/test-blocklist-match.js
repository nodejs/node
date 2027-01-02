'use strict';

require('../common');

// Tests blockList.match(). The test of ranges also uses it with random rules.

const assert = require('assert');
const { BlockList, SocketAddress } = require('net');

const blockList = new BlockList();
blockList.addRange('10.0.0.0', '10.1.2.3');
blockList.addCIDRs(['10.1.0.0/16', '10.0.0.0/8', '::/0', '10.1.2.4/32', '10.1.2.3/32']);
blockList.addRange('9.0.0.0', '11.0.0.0');
blockList.addRange('10.1.2.4', '10.1.2.5');
blockList.addAddress('10.1.2.3');

const expected = [
  'Address: IPv4 10.1.2.3',
  'Subnet: IPv4 10.1.2.3/32',
  'Subnet: IPv6 ::/0',
  'Subnet: IPv4 10.0.0.0/8',
  'Subnet: IPv4 10.1.0.0/16',
  'Range: IPv4 9.0.0.0-11.0.0.0',
  'Range: IPv4 10.0.0.0-10.1.2.3',
];
assert.deepStrictEqual(blockList.match('10.1.2.3'), expected);
assert.deepStrictEqual(blockList.match('10.1.2.3', 'ipv4'), expected);
assert.deepStrictEqual(blockList.match('::ffff:10.1.2.3'), expected);
assert.deepStrictEqual(blockList.match('::ffff:10.1.2.3', 'ipv6'), expected);
assert.deepStrictEqual(blockList.match(new SocketAddress({ address: '10.1.2.3' })), expected);
assert.deepStrictEqual(blockList.match('2001:db8::1'), ['Subnet: IPv6 ::/0']);

// The rules can be added to another list.
const restored = new BlockList();
restored.fromJSON(blockList.match('10.1.2.3'));
assert.deepStrictEqual(restored.match('10.1.2.3').sort(), expected.sort());

blockList.removeCIDR('::/0');
assert.deepStrictEqual(blockList.match('2001:db8::1'), []);
assert.deepStrictEqual(blockList.match('12.0.0.0'), []);
assert.deepStrictEqual(new BlockList().match('1.1.1.1'), []);

// As with check(), an address that is not valid is not blocked.
for (const address of ['', '10.1.2', 'localhost'])
  assert.deepStrictEqual(blockList.match(address), []);
assert.deepStrictEqual(blockList.match('10.1.2.3', 'ipv6'), []);

assert.throws(() => blockList.match(), { code: 'ERR_INVALID_ARG_TYPE' });
assert.throws(() => blockList.match(1), { code: 'ERR_INVALID_ARG_TYPE' });
assert.throws(() => blockList.match('1.1.1.1', null), { code: 'ERR_INVALID_ARG_TYPE' });
assert.throws(() => blockList.match('1.1.1.1', 'ipv5'), { code: 'ERR_INVALID_ARG_VALUE' });

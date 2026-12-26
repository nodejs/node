'use strict';

require('../common');

// Tests that the methods of net.BlockList detect the family of an address that
// is a string if they are called without one.

const assert = require('assert');
const { BlockList, SocketAddress } = require('net');

{
  const blockList = new BlockList();
  blockList.addAddress('fe80::1');
  blockList.addAddress('1.1.1.1');
  blockList.addAddress('::2', undefined);
  blockList.addAddresses(['2.2.2.2', '2001:db8::1', '::ffff:3.3.3.3',
                          new SocketAddress({ address: '4.4.4.4' })]);
  blockList.addRange('2001:db8:1::', '2001:db8:1::ff');
  blockList.addSubnet('2001:db8:2::', 48);
  // The ends of a range can be of different families, as they can be with
  // SocketAddress.
  blockList.addRange('9.9.9.9', '::ffff:9.9.9.10');

  for (const [address, family] of [
    ['fe80::1', 'ipv6'],
    ['1.1.1.1', 'ipv4'],
    ['::ffff:1.1.1.1', 'ipv6'],
    ['::2', 'ipv6'],
    ['2.2.2.2', 'ipv4'],
    ['2001:db8::1', 'ipv6'],
    ['3.3.3.3', 'ipv4'],
    ['4.4.4.4', 'ipv4'],
    ['2001:db8:1::80', 'ipv6'],
    ['2001:db8:2:3::4', 'ipv6'],
    ['9.9.9.10', 'ipv4'],
  ]) {
    assert.strictEqual(blockList.check(address), true, address);
    assert.strictEqual(blockList.check(address, undefined), true, address);
    assert.strictEqual(blockList.check(address, family), true, address);
    // An address is not valid for the other family.
    const other = family === 'ipv4' ? 'ipv6' : 'ipv4';
    assert.strictEqual(blockList.check(address, other), false, address);
  }
  // Characters that do not fit into one byte take another path.
  for (const address of ['', ':', '::3', '1.1.1.2', '1.1.1', 'localhost', '\u{1f600}', '::1\u{1f600}'])
    assert.strictEqual(blockList.check(address), false, address);

  assert.strictEqual(blockList.removeAddress('fe80::1'), true);
  assert.strictEqual(blockList.removeAddresses(['1.1.1.1', '::2']), 2);
  assert.strictEqual(blockList.removeRange('2001:db8:1::', '2001:db8:1::ff'), true);
  assert.strictEqual(blockList.removeSubnet('2001:db8:2::', 48), true);
}

{
  const blockList = new BlockList();
  const invalidAddress = { code: 'ERR_INVALID_ADDRESS' };
  for (const address of ['', ':', '1.1.1', '1::2::3', 'localhost']) {
    assert.throws(() => blockList.addAddress(address), invalidAddress);
    assert.throws(() => blockList.addAddresses(['1.1.1.1', address]), invalidAddress);
    assert.throws(() => blockList.addRange(address, '1.1.1.1'), invalidAddress);
    assert.throws(() => blockList.addRange('1.1.1.1', address), invalidAddress);
    assert.throws(() => blockList.addSubnet(address, 8), invalidAddress);
  }
  // A family that is given is not overridden.
  assert.throws(() => blockList.addAddress('::1', 'ipv4'), invalidAddress);
  assert.throws(() => blockList.addAddress('1.1.1.1', 'ipv6'), invalidAddress);
  // The prefix is checked for the detected family.
  assert.throws(() => blockList.addSubnet('1.1.1.1', 33), { code: 'ERR_OUT_OF_RANGE' });
  blockList.addSubnet('::', 33);

  for (const method of ['addAddress', 'removeAddress', 'check'])
    assert.throws(() => blockList[method]('::1', null), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => blockList.addAddresses(['::1'], null), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => blockList.addRange('::1', '::2', null), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => blockList.addSubnet('::1', 8, null), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.strictEqual(blockList.size, 1);
}

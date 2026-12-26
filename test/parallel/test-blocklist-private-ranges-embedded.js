'use strict';

require('../common');

// Tests that BlockList.PRIVATE_RANGES includes the IPv6 addresses that embed a
// private IPv4 address, and not those that embed a public one.

const assert = require('assert');
const { BlockList } = require('net');

const blockList = new BlockList();
blockList.addCIDRs(BlockList.PRIVATE_RANGES);

// Returns the NAT64 (RFC 6052) and 6to4 (RFC 3056) forms of an IPv4 address.
function embed(address) {
  const [a, b, c, d] = address.split('.').map(Number);
  const high = (a << 8 | b).toString(16);
  const low = (c << 8 | d).toString(16);
  return [`64:ff9b::${address}`, `2002:${high}:${low}::1`];
}

// The first and last address of each private IPv4 range.
for (const address of [
  '0.0.0.0', '0.255.255.255',
  '10.0.0.0', '10.255.255.255',
  '100.64.0.0', '100.127.255.255',
  '127.0.0.0', '127.255.255.255',
  '169.254.0.0', '169.254.255.255',
  '172.16.0.0', '172.31.255.255',
  '192.0.0.0', '192.0.0.255',
  '192.168.0.0', '192.168.255.255',
  '198.18.0.0', '198.19.255.255',
  '240.0.0.0', '255.255.255.255',
]) {
  assert.strictEqual(blockList.check(address), true, address);
  for (const embedded of [...embed(address), `::${address}`])
    assert.strictEqual(blockList.check(embedded, 'ipv6'), true, embedded);
}

// The addresses next to each range, and other public addresses.
for (const address of [
  '1.0.0.0',
  '9.255.255.255', '11.0.0.0',
  '100.63.255.255', '100.128.0.0',
  '126.255.255.255', '128.0.0.0',
  '169.253.255.255', '169.255.0.0',
  '172.15.255.255', '172.32.0.0',
  '191.255.255.255', '192.0.1.0',
  '192.167.255.255', '192.169.0.0',
  '198.17.255.255', '198.20.0.0',
  '239.255.255.255',
  '8.8.8.8',
]) {
  assert.strictEqual(blockList.check(address), false, address);
  for (const embedded of embed(address))
    assert.strictEqual(blockList.check(embedded, 'ipv6'), false, embedded);
}

// The NAT64 prefix for local use (RFC 8215).
assert.strictEqual(blockList.check('64:ff9b:1::8.8.8.8', 'ipv6'), true);
assert.strictEqual(blockList.check('64:ff9b:2::', 'ipv6'), false);

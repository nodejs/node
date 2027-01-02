'use strict';

require('../common');

// Tests how the range and subnet rules of a net.BlockList combine: with each
// other, when some of them are removed, and across address families.

const assert = require('assert');
const { BlockList, SocketAddress } = require('net');

const kMaxIPv6 = 'ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff';

// An IPv6 range matches the IPv4 addresses that it contains, as a subnet does.
{
  const everything = [
    (blockList) => blockList.addSubnet('::', 0, 'ipv6'),
    (blockList) => blockList.addRange('::', kMaxIPv6, 'ipv6'),
    (blockList) => blockList.addRange('::1', '::ffff:2.0.0.0', 'ipv6'),
    (blockList) => blockList.addRange('::ffff:1.0.0.0', '2001:db8::', 'ipv6'),
  ];
  for (const addRule of everything) {
    const blockList = new BlockList();
    addRule(blockList);
    assert.strictEqual(blockList.check('1.2.3.4'), true);
    assert.strictEqual(blockList.check('::ffff:1.2.3.4', 'ipv6'), true);
  }

  const blockList = new BlockList();
  blockList.addRange('::1', '::ffff:2.0.0.0', 'ipv6');
  assert.strictEqual(blockList.check('2.0.0.0'), true);
  assert.strictEqual(blockList.check('2.0.0.1'), false);

  // An IPv6 range that contains no IPv4-mapped address matches no IPv4 address.
  blockList.clear();
  blockList.addRange('::1:0:0:0', kMaxIPv6, 'ipv6');
  blockList.addRange('::', '::fffe:ffff:ffff', 'ipv6');
  assert.strictEqual(blockList.check('0.0.0.0'), false);
  assert.strictEqual(blockList.check('255.255.255.255'), false);
}

// The ends of a range can be of different families.
{
  const ipv4 = new SocketAddress({ address: '1.2.3.4', port: 80 });
  const ipv6 = new SocketAddress({ address: '2001:db8::', family: 'ipv6' });
  const blockList = new BlockList();
  blockList.addRange(ipv4, ipv6);
  assert.throws(() => blockList.addRange(ipv6, ipv4), {
    code: 'ERR_INVALID_ARG_VALUE',
  });

  const restored = new BlockList();
  restored.fromJSON(blockList.toJSON());
  for (const list of [blockList, restored]) {
    assert.deepStrictEqual(list.rules,
                           ['Range: IPv6 ::ffff:1.2.3.4-2001:db8::']);
    assert.strictEqual(list.check('1.2.3.3'), false);
    assert.strictEqual(list.check('1.2.3.4'), true);
    assert.strictEqual(list.check('2001:db8::', 'ipv6'), true);
    assert.strictEqual(list.check('2001:db8::1', 'ipv6'), false);
  }
}

// Ports do not matter when a rule is removed, as they do not when it is
// checked.
{
  const start = new SocketAddress({ address: '10.0.0.1', port: 80 });
  const end = new SocketAddress({ address: '10.0.0.9', port: 80 });
  const blockList = new BlockList();
  blockList.addAddress(start);
  blockList.addRange(start, end);
  blockList.addSubnet(start, 24);
  blockList.removeAddress('10.0.0.1');
  blockList.removeRange('10.0.0.1', '10.0.0.9');
  blockList.removeSubnet('10.0.0.1', 24);
  assert.strictEqual(blockList.size, 0);
  assert.strictEqual(blockList.check(start), false);
}

// Subnets and ranges are listed newest first. A rule of the same type that
// covers the same addresses is replaced.
{
  const blockList = new BlockList();
  blockList.addRange('10.0.0.1', '10.0.0.9');
  blockList.addSubnet('10.1.2.3', 8);
  blockList.addRange('10.0.0.1', '10.0.0.8');
  blockList.addSubnet('10.0.0.0', 9);
  blockList.addRange('::ffff:10.0.0.1', '::ffff:10.0.0.9', 'ipv6');
  assert.deepStrictEqual(blockList.rules, [
    'Subnet: IPv4 10.0.0.0/9',
    'Subnet: IPv4 10.1.2.3/8',
    'Range: IPv6 ::ffff:10.0.0.1-::ffff:10.0.0.9',
    'Range: IPv4 10.0.0.1-10.0.0.8',
  ]);
  blockList.addSubnet('::ffff:10.0.0.0', 104, 'ipv6');
  assert.deepStrictEqual(blockList.rules.slice(0, 2), [
    'Subnet: IPv6 ::ffff:10.0.0.0/104',
    'Subnet: IPv4 10.0.0.0/9',
  ]);
  assert.strictEqual(blockList.size, 4);

  // The same addresses can be written in another way to remove the rule.
  blockList.removeSubnet('10.200.0.0', 8);
  assert.strictEqual(blockList.size, 3);
  assert.strictEqual(blockList.check('10.200.0.0'), false);
  assert.strictEqual(blockList.check('10.100.0.0'), true);
  blockList.removeSubnet('10.0.0.0', 9);
  assert.strictEqual(blockList.check('10.0.0.10'), false);
  assert.strictEqual(blockList.check('10.0.0.9'), true);

  // A rule of another type is not removed, even if it covers the same
  // addresses.
  blockList.addRange('10.0.0.0', '10.255.255.255');
  blockList.removeSubnet('10.0.0.0', 8);
  assert.strictEqual(blockList.check('10.200.0.0'), true);
}

// Addresses are listed in ascending order.
{
  const blockList = new BlockList();
  blockList.addAddresses(['10.0.0.10', '9.9.9.9', '10.0.0.9', '200.0.0.1']);
  blockList.addAddresses(['::1', '2001:db8::'], 'ipv6');
  assert.deepStrictEqual(blockList.rules, [
    'Address: IPv6 ::1',
    'Address: IPv4 9.9.9.9',
    'Address: IPv4 10.0.0.9',
    'Address: IPv4 10.0.0.10',
    'Address: IPv4 200.0.0.1',
    'Address: IPv6 2001:db8::',
  ]);
}

// Rules that touch each other can be removed one by one.
{
  const blockList = new BlockList();
  const cidrs = Array.from({ length: 256 }, (_, i) => `10.0.${i}.0/24`);
  blockList.addCIDRs(cidrs);
  blockList.removeCIDR('10.0.0.0/24');
  blockList.removeCIDR('10.0.100.0/24');
  blockList.removeCIDR('10.0.255.0/24');
  for (let i = 0; i < 256; i++) {
    const expected = i !== 0 && i !== 100 && i !== 255;
    assert.strictEqual(blockList.check(`10.0.${i}.0`), expected);
    assert.strictEqual(blockList.check(`10.0.${i}.255`), expected);
  }
  assert.strictEqual(blockList.size, 253);
}

// Adds and removes random rules, and compares every check with a list of rules
// that is searched one by one. The addresses are from small areas so that rules
// often overlap, touch, contain each other and are equal.
{
  // A linear congruential generator, so that a failure can be reproduced.
  let seed = 1;
  const random = (limit) => {
    seed = (Math.imul(seed, 1103515245) + 12345) >>> 0;
    return (seed >>> 8) % limit;
  };

  const kMapped = 0xffff_0000_0000n;
  const kMax = (1n << 128n) - 1n;
  // The start and the end of the IPv4-mapped block, the point where the two
  // 64-bit halves of an address meet, and the first and last addresses.
  const kAreas = [
    kMapped, kMapped + 0xffff_ffffn, 1n << 64n, 0n, kMax,
  ];
  const kSpread = 40;

  const randomAddress = () => {
    const value = kAreas[random(kAreas.length)] +
      BigInt(random(kSpread) - kSpread / 2);
    return value < 0n ? 0n : value > kMax ? kMax : value;
  };
  const isMapped = (value) => value >> 32n === 0xffffn;
  const toIPv4 = (value) => [24n, 16n, 8n, 0n]
    .map((shift) => (value >> shift) & 0xffn).join('.');
  const toIPv6 = (value) => Array.from({ length: 8 }, (_, i) =>
    ((value >> BigInt(112 - i * 16)) & 0xffffn).toString(16)).join(':');
  const format = (value, family) =>
    (family === 'ipv4' ? toIPv4(value) : toIPv6(value));

  const probes = kAreas.flatMap((area) =>
    Array.from({ length: kSpread + 8 },
               (_, i) => area + BigInt(i - kSpread / 2 - 4)))
    .filter((value) => value >= 0n && value <= kMax);

  const blockList = new BlockList();
  let rules = [];

  for (let step = 0; step < 1500; step++) {
    const action = random(20);
    if (action === 0 && random(10) === 0) {
      blockList.clear();
      rules = [];
    } else if (action < 9 && rules.length > 0) {
      const [rule] = rules.splice(random(rules.length), 1);
      blockList[`remove${rule.type}`](...rule.args);
    } else {
      let first = randomAddress();
      let last = first;
      const type = ['Address', 'Range', 'Range', 'Subnet', 'Subnet'][random(5)];
      if (type === 'Range') {
        // Most ranges are short, so that they do not all overlap.
        last = random(8) === 0 ? randomAddress() : first + BigInt(random(6));
        if (last > kMax) last = kMax;
        if (last < first) [first, last] = [last, first];
      }
      const family = isMapped(first) && isMapped(last) && random(2) === 0 ?
        'ipv4' : 'ipv6';
      const args = [format(first, family)];
      if (type === 'Range') {
        args.push(format(last, family));
      } else if (type === 'Subnet') {
        const hostBits = random(12) === 0 ?
          random(family === 'ipv4' ? 33 : 129) : random(5);
        args.push((family === 'ipv4' ? 32 : 128) - hostBits);
        const size = 1n << BigInt(hostBits);
        first -= first % size;
        last = first + size - 1n;
      }
      args.push(family);
      // Rules of one type that cover the same addresses are one rule.
      if (!rules.some((r) => r.type === type && r.first === first &&
                             r.last === last)) {
        rules.push({ type, args, first, last });
      }
      blockList[`add${type}`](...args);
    }

    assert.strictEqual(blockList.size, rules.length);
    for (const value of probes) {
      const expected = rules.some((r) => r.first <= value && value <= r.last);
      for (const family of isMapped(value) ? ['ipv4', 'ipv6'] : ['ipv6']) {
        const address = format(value, family);
        // The message is only built for a failure because listing the rules is
        // slow.
        if (blockList.check(address, family) !== expected) {
          assert.fail(`step ${step}: ${address} should be ${expected} with ` +
                      `rules:\n${blockList.rules.join('\n')}`);
        }
      }
    }

    // match() returns as many rules as cover the address, and check() would not
    // return true for a list of the other rules.
    const value = probes[random(probes.length)];
    const matches = blockList.match(format(value, 'ipv6'));
    assert.strictEqual(
      matches.length,
      rules.filter((r) => r.first <= value && value <= r.last).length);
    const others = new BlockList();
    others.fromJSON(blockList.rules.filter((rule) => !matches.includes(rule)));
    assert.strictEqual(others.check(format(value, 'ipv6')), false);
  }
}

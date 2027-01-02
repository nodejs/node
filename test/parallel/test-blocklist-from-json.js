'use strict';

const common = require('../common');

// Tests that blockList.fromJSON() does not skip or misread malformed rules.

const assert = require('assert');
const { BlockList } = require('net');

const valid = [
  'Address: IPv4 10.0.0.5',
  'Address: IPv6 2001:0db8:85a3:0000:0000:8a2e:0370:7334',
  'Subnet: IPv4 192.168.1.0/24',
  'Subnet: IPv6 ::ffff:10.0.0.0/120',
  'Range: IPv4 192.168.2.1-192.168.2.10',
  'Range: IPv6 2001:db8:1234::1-2001:db8:1234::10',
];

{
  const blockList = new BlockList();
  blockList.fromJSON(valid);
  assert.strictEqual(blockList.size, valid.length);
  const restored = new BlockList();
  restored.fromJSON(JSON.stringify(blockList));
  assert.deepStrictEqual(restored.toJSON().sort(), blockList.toJSON().sort());
}

// Case and surrounding white space do not matter.
{
  const blockList = new BlockList();
  blockList.fromJSON([' address: ipv4 10.0.0.5\n', 'SUBNET: IPV6 2001:DB8::/32']);
  assert.deepStrictEqual(blockList.rules, [
    'Address: IPv4 10.0.0.5',
    'Subnet: IPv6 2001:db8::/32',
  ]);
}

// Addresses and subnets do not need the type of the rule.
{
  const blockList = new BlockList();
  blockList.fromJSON(['10.0.0.5', ' 192.168.1.0/24\n', '2001:DB8::/32', '::1', '1.1.1.1/8']);
  assert.deepStrictEqual(blockList.rules, [
    'Address: IPv6 ::1',
    'Address: IPv4 10.0.0.5',
    'Subnet: IPv4 1.1.1.1/8',
    'Subnet: IPv6 2001:db8::/32',
    'Subnet: IPv4 192.168.1.0/24',
  ]);
}

// Strings that do not look like a rule are ignored.
{
  const blockList = new BlockList();
  blockList.fromJSON(['', '1', '2024', '# comment', 'example.com', 'e.g. this',
                      'note: something', 'version 1.2.3', '; 10.0.0.0/8']);
  assert.strictEqual(blockList.size, 0);
}

// A malformed rule throws, and none of the rules are added.
for (const [rule, code = 'ERR_INVALID_ARG_VALUE'] of [
  ['Address: IPv4 1.2.3.4.5', 'ERR_INVALID_ADDRESS'],
  ['Address: IPv4 1.2.3.4/24'],
  ['Address: IPv4 1.2.3.4 # comment'],
  ['Address: 1.2.3.4'],
  ['Adress: IPv4 1.2.3.4'],
  ['Subnet: IPv4 10.0.0.0'],
  ['Subnet: IPv4 10.0.0.0/'],
  ['Subnet: IPv4 10.0.0.0/2455'],
  ['Subnet: IPv6 2001:db8::/'],
  ['Subnet: IPv5 10.0.0.0/8'],
  ['Range: IPv4 10.0.0.1'],
  ['Range: IPv4 10.0.0.1 - 10.0.0.9'],
  ['Range: IPv4 10.0.0.1-10.0.0.9-10.0.0.11'],
  ['10.0.0', 'ERR_INVALID_ADDRESS'],
  ['300.0.0.1', 'ERR_INVALID_ADDRESS'],
  ['10.0.0/8', 'ERR_INVALID_ADDRESS'],
  ['2001:db8:::/32', 'ERR_INVALID_ADDRESS'],
  ['10.0.0.0/33', 'ERR_OUT_OF_RANGE'],
  ['10.0.0.0/2455'],
  ['10.0.0.0/'],
  ['10/8'],
  ['10.0.0.0/8 # comment'],
  ['10.0.0.0/8, 11.0.0.0/8'],
  ['10.0.0.1-10.0.0.9'],
  ['10.0.0.1:80', 'ERR_INVALID_ADDRESS'],
  ['fe80::1%eth0'],
]) {
  const blockList = new BlockList();
  for (const data of [[rule], JSON.stringify([rule])])
    assert.throws(() => blockList.fromJSON(data), { code });
  if (code === 'ERR_INVALID_ARG_VALUE') {
    assert.throws(() => blockList.fromJSON([...valid, rule]), { code });
    assert.strictEqual(blockList.size, 0);
  }
}

// A block list that was cloned can also load rules.
{
  const { port1, port2 } = new MessageChannel();
  port1.onmessage = common.mustCall(({ data }) => {
    data.fromJSON(valid);
    assert.strictEqual(data.size, valid.length);
    port1.close();
  });
  port2.postMessage(new BlockList());
}

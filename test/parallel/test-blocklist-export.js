'use strict';

require('../common');

// Tests blockList.export() and blockList.import().

const assert = require('assert');
const { BlockList } = require('net');

const hex = (string) => new Uint8Array(Buffer.from(string.replace(/\s/g, ''), 'hex'));

function importHex(string) {
  const blockList = new BlockList();
  blockList.import(hex(string));
  return blockList;
}

const empty = 'a4 0001 0180 0280 0380';

// The exact encoding. The tags d834 and d836 are those of RFC 9164.
{
  const blockList = new BlockList();
  assert.deepStrictEqual(blockList.export(), hex(empty));

  blockList.addAddress('::1', 'ipv6');
  blockList.addAddress('10.0.0.5');
  blockList.addAddress('10.0.0.4');
  blockList.addAddress('::ffff:10.0.0.6', 'ipv6');
  blockList.addSubnet('192.168.1.0', 24);
  blockList.addSubnet('10.1.2.3', 8);
  blockList.addSubnet('0.0.0.0', 0);
  blockList.addSubnet('2001:db8::', 32, 'ipv6');
  blockList.addRange('10.0.0.1', '10.0.0.9');
  blockList.addRange('::1', '2001:db8::', 'ipv6');

  const data = blockList.export();
  assert(data instanceof Uint8Array);
  assert.deepStrictEqual(data, hex(`
    a4
      00 01
      01 84
        d836 50 00000000000000000000000000000001
        d834 44 0a000004
        d834 44 0a000005
        d836 50 00000000000000000000ffff0a000006
      02 84
        d834 82 1818 43 c0a801
        d834 82 44 0a010203 08
        d834 82 00 40
        d836 82 1820 44 20010db8
      03 82
        82 d834 44 0a000001 d834 44 0a000009
        82 d836 50 00000000000000000000000000000001
           d836 50 20010db8000000000000000000000000
  `));

  const copy = new BlockList();
  copy.import(data);
  assert.deepStrictEqual(copy.rules.sort(), blockList.rules.sort());
  assert.deepStrictEqual(copy.export(), data);

  // The network address of a subnet is kept, so that the rule can be removed.
  copy.removeSubnet('10.1.2.3', 8);
  assert.strictEqual(copy.size, blockList.size - 1);

  // The rules are added to those that exist.
  const other = new BlockList();
  other.addAddress('1.1.1.1');
  other.import(data);
  assert.strictEqual(other.size, blockList.size + 1);
  assert.strictEqual(other.check('1.1.1.1'), true);
}

// The order in which addresses are added does not matter.
{
  const addresses = Array.from({ length: 1000 }, (_, i) => `10.0.${i >> 8}.${i & 255}`);
  const a = new BlockList();
  const b = new BlockList();
  a.addAddresses(addresses);
  b.addAddresses(addresses.toReversed());
  assert.deepStrictEqual(a.export(), b.export());
}

// A view of part of a larger buffer, and other sources of a Uint8Array.
{
  const data = hex(`ffff ${empty} ffff`).subarray(2, -2);
  new BlockList().import(data);
  new BlockList().import(Buffer.from(data));
}

for (const value of [undefined, null, '', [], {}, new ArrayBuffer(8),
                     new Uint16Array(8), new DataView(new ArrayBuffer(8))]) {
  assert.throws(() => new BlockList().import(value), {
    code: 'ERR_INVALID_ARG_TYPE',
  });
}

// Valid data that export() does not produce: keys in any order, missing keys, a
// range with one end of each family, and lengths that are not the shortest.
assert.deepStrictEqual(importHex('a2 01 81 d83444 01020304 00 01').rules,
                       ['Address: IPv4 1.2.3.4']);
assert.deepStrictEqual(importHex('a1 0001').rules, []);
assert.deepStrictEqual(
  importHex(`a2 0001 03 81 82 d83444 01020304
             d83650 20010db8000000000000000000000000`).rules,
  ['Range: IPv6 ::ffff:1.2.3.4-2001:db8::']);
assert.deepStrictEqual(
  importHex('b80200 1801 01 990001 d8345804 01020304').rules,
  ['Address: IPv4 1.2.3.4']);

// As in the export format of Histogram, unknown keys are ignored, and data
// without a version is version 1.
assert.deepStrictEqual(
  importHex(`a5 04 82 01 a1 00 d834 41 0a
             01 81 d83444 01020304
             1903e8 fb 3ff0000000000000
             0001
             05 63 616263`).rules,
  ['Address: IPv4 1.2.3.4']);
assert.deepStrictEqual(importHex('a1 01 81 d83444 01020304').rules,
                       ['Address: IPv4 1.2.3.4']);
assert.deepStrictEqual(importHex('a0').rules, []);

for (const [name, data] of Object.entries({
  'no data': '',
  'not a map': '80',
  'unknown version': 'a1 0002',
  'version 0': 'a1 0000',
  'unknown version after the rules': 'a2 01 81 d83444 01020304 0002',
  'version that is not an integer': 'a1 00 41 01',
  'unknown key without a value': 'a2 0001 04',
  'unknown key with a value that is not valid': 'a2 0001 04 5bffffffffffffffff',
  'key that is not an integer': 'a2 0001 4080',
  'key that occurs twice': 'a3 0001 0180 0180',
  'data after the end': `${empty} 00`,
  'map of indefinite length': 'bf 0001 ff',
  'array of indefinite length': 'a2 0001 01 9f ff',
  'more rules than data': 'a2 0001 01 9bffffffffffffffff',
  'length beyond the data': 'a2 0001 01 81 d834 5bffffffffffffffff',
  'address without a tag': 'a2 0001 01 81 44 01020304',
  'unknown tag': 'a2 0001 01 81 d835 44 01020304',
  'short address': 'a2 0001 01 81 d834 43 010203',
  'IPv6 address of 4 bytes': 'a2 0001 01 81 d836 44 01020304',
  'IPv4 address of 16 bytes':
    'a2 0001 01 81 d834 50 00000000000000000000000000000001',
  'text instead of bytes': 'a2 0001 01 81 d834 64 31313131',
  'subnet in addresses': 'a2 0001 01 81 d834 82 08 41 0a',
  'IPv4 prefix over 32': 'a2 0001 02 81 d834 82 1821 44 0a000001',
  'IPv6 prefix over 128':
    'a2 0001 02 81 d836 82 1881 50 00000000000000000000000000000001',
  'address prefix over 32': 'a2 0001 02 81 d834 82 44 0a000001 1821',
  'prefix that would wrap': 'a2 0001 02 81 d834 82 1b0000000100000008 41 0a',
  'prefix with a trailing zero': 'a2 0001 02 81 d834 82 10 42 0a00',
  'prefix with bits after it': 'a2 0001 02 81 d834 82 08 42 0a01',
  'prefix with too many bytes': 'a2 0001 02 81 d834 82 1820 45 0a00000101',
  'subnet with a zone': 'a2 0001 02 81 d834 83 44 0a000001 08 01',
  'range that starts after its end':
    'a2 0001 03 81 82 d83444 0a000002 d83444 0a000001',
  'range of three': `a2 0001 03 81 83 d83444 0a000001 d83444 0a000002
                     d83444 0a000003`,
  // The first rule is valid, but must not be added.
  'valid rule before one that is not':
    'a2 0001 01 82 d83444 01020304 d83443 010203',
  'valid rules before a key that occurs twice':
    'a3 0001 01 81 d83444 01020304 0180',
})) {
  const blockList = new BlockList();
  assert.throws(() => blockList.import(hex(data)), {
    code: 'ERR_INVALID_ARG_VALUE',
    message: 'Invalid BlockList export data',
  }, name);
  assert.strictEqual(blockList.size, 0, name);
}

// Damaged data is rejected, or read as other rules that are valid. In that case
// exporting them again must work.
{
  const blockList = new BlockList();
  blockList.addCIDRs(['10.0.0.0/8', '10.1.2.3/9', '2001:db8::/33']);
  blockList.addAddress('1.2.3.4');
  blockList.addRange('::1', '::f', 'ipv6');
  const data = blockList.export();

  for (let length = 0; length < data.length; length++) {
    assert.throws(() => new BlockList().import(data.slice(0, length)), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
  }
  for (let i = 0; i < data.length; i++) {
    for (let value = 0; value < 256; value++) {
      const damaged = data.slice();
      damaged[i] = value;
      const copy = new BlockList();
      try {
        copy.import(damaged);
      } catch (err) {
        assert.strictEqual(err.code, 'ERR_INVALID_ARG_VALUE');
        assert.strictEqual(copy.size, 0);
        continue;
      }
      const again = new BlockList();
      again.import(copy.export());
      assert.deepStrictEqual(again.rules.sort(), copy.rules.sort());
    }
  }
}

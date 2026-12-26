'use strict';

require('../common');

// Tests that blockList.check() rejects an unknown address family.

const assert = require('assert');
const { BlockList } = require('net');

const blockList = new BlockList();
blockList.addAddress('::1', 'ipv6');
blockList.addAddress('1.2.3.4');

for (const family of ['', 'ipv5', 'ipv46', ' ipv6', 'bogus']) {
  for (const address of ['::1', '1.2.3.4']) {
    assert.throws(() => blockList.check(address, family), {
      code: 'ERR_INVALID_ARG_VALUE',
      name: 'TypeError',
      message: "The argument 'family' must be 'ipv4' or 'ipv6'. " +
               `Received '${family}'`,
    });
  }
}

assert.strictEqual(blockList.check('::1', 'iPv6'), true);
assert.strictEqual(blockList.check('1.2.3.4', 'iPv4'), true);

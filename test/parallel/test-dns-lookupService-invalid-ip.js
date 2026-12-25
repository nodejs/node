// Flags: --expose-internals
'use strict';

const common = require('../common');
const assert = require('node:assert');
const dns = require('node:dns');
const { internalBinding } = require('internal/test/binding');
const { GetNameInfoReqWrap, getnameinfo } = internalBinding('cares_wrap');
const { UV_EINVAL } = internalBinding('uv');

// Calling the native getnameinfo binding with an unparseable IP must return
// UV_EINVAL rather than aborting via a fatal CHECK.
assert.strictEqual(
  getnameinfo(new GetNameInfoReqWrap(), 'not-an-ip', 80),
  UV_EINVAL
);

// In libuv < 1.53.0, uv_ip6_addr() truncates the pre-zone address part to
// 39 bytes, causing parsing to fail for 40+ byte IPv4-embedded IPv6 literals
// with a zone identifier even though net.isIP() accepts them.
const [uvMajor, uvMinor] = process.versions.uv.split('.').map(Number);
if (uvMajor === 1 && uvMinor < 53) {
  const addresses = [
    '0001:0002:0003:0004:0005:0006:10.10.10.10%eth0',
    'ffff:ffff:ffff:ffff:ffff:1:255.255.255.1%eth0',
  ];

  for (const address of addresses) {
    assert.throws(
      () => dns.lookupService(address, 80, common.mustNotCall()),
      {
        code: 'EINVAL',
        syscall: 'getnameinfo',
      }
    );

    assert.rejects(
      dns.promises.lookupService(address, 80),
      {
        code: 'EINVAL',
        syscall: 'getnameinfo',
      }
    ).then(common.mustCall());
  }
}

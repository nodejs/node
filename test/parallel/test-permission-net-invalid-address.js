// Flags: --expose-internals --permission --allow-fs-read=*
'use strict';

const common = require('../common');
const { isMainThread } = require('worker_threads');

if (!isMainThread) {
  common.skip('This test only works on a main thread');
}

const assert = require('assert');
const dc = require('diagnostics_channel');
const { internalBinding } = require('internal/test/binding');
const { TCP, TCPConnectWrap, constants } = internalBinding('tcp_wrap');
const { UDP, SendWrap } = internalBinding('udp_wrap');
const { UV_EINVAL } = internalBinding('uv');

// An address that cannot be parsed fails with EINVAL before the network
// permission is checked.

dc.subscribe('node:permission-model:net', common.mustNotCall());

{
  const handle = new TCP(constants.SOCKET);
  assert.strictEqual(handle.bind('invalid', 0), UV_EINVAL);
  assert.strictEqual(handle.bind6('invalid', 0), UV_EINVAL);
  assert.strictEqual(
    handle.connect(new TCPConnectWrap(), 'invalid', 80), UV_EINVAL);
  assert.strictEqual(
    handle.connect6(new TCPConnectWrap(), 'invalid', 80), UV_EINVAL);
  handle.close();
}

{
  const handle = new UDP();
  assert.strictEqual(handle.bind('invalid', 0, 0), UV_EINVAL);
  assert.strictEqual(handle.bind6('invalid', 0, 0), UV_EINVAL);
  assert.strictEqual(handle.connect('invalid', 80), UV_EINVAL);
  assert.strictEqual(handle.connect6('invalid', 80), UV_EINVAL);

  const buffers = [Buffer.from('a')];
  assert.strictEqual(
    handle.send(new SendWrap(), buffers, 1, 80, 'invalid', false), UV_EINVAL);
  assert.strictEqual(
    handle.send6(new SendWrap(), buffers, 1, 80, 'invalid', false), UV_EINVAL);
  handle.close();
}

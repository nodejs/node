'use strict';

// Settings that have a dedicated option can also be set by their numeric
// identifier in `customSettings`.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');

for (const [id, name, value, customValue = value] of [
  [1, 'headerTableSize', 8192],
  [2, 'enablePush', false, 0],
  [2, 'enablePush', true, 1],
  [3, 'maxConcurrentStreams', 100],
  [4, 'initialWindowSize', 1000],
  [5, 'maxFrameSize', 20000],
  [6, 'maxHeaderListSize', 3000],
  [8, 'enableConnectProtocol', true, 1],
]) {
  assert.deepStrictEqual(
    http2.getPackedSettings({ customSettings: { [id]: customValue } }),
    http2.getPackedSettings({ [name]: value }));
}

// The value of a custom setting can be 0.
assert.deepStrictEqual(
  http2.getPackedSettings({ customSettings: { 100: 0 } }),
  Buffer.from([0, 100, 0, 0, 0, 0]));

for (const [id, value] of [
  [0, 1],
  [2, 2],
  [4, 2 ** 31],
  [5, 16383],
  [5, 2 ** 24],
  [8, 2],
  [9, 2],
]) {
  assert.throws(
    () => http2.getPackedSettings({ customSettings: { [id]: value } }),
    { code: 'ERR_HTTP2_INVALID_SETTING_VALUE', name: 'RangeError' });
}

// The default window size does not replace the custom setting.
{
  const server = http2.createServer();
  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`, {
      settings: { customSettings: { 4: 1000 } },
    });
    client.on('localSettings', common.mustCall((settings) => {
      assert.strictEqual(settings.initialWindowSize, 1000);
      client.close();
      server.close();
    }));
  }));
}

// SETTINGS_NO_RFC7540_PRIORITIES must not change after the first SETTINGS
// frame. This is only detected by nghttp2.
{
  const server = http2.createServer();
  server.listen(0, common.mustCall(() => {
    const client = http2.connect(`http://localhost:${server.address().port}`);
    client.on('connect', common.mustCall(() => {
      client.settings({ customSettings: { 9: 1 } }, common.mustCall((err) => {
        assert.strictEqual(err.code, 'ERR_HTTP2_SETTINGS_CANCEL');
      }));
    }));
    client.on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_HTTP2_ERROR');
      assert.strictEqual(err.errno, http2.constants.NGHTTP2_ERR_INVALID_ARGUMENT);
    }));
    client.on('close', common.mustCall(() => server.close()));
  }));
}

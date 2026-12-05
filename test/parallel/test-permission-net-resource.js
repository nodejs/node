// Flags: --permission --allow-fs-read=*
'use strict';

const common = require('../common');
const { isMainThread } = require('worker_threads');

if (!isMainThread) {
  common.skip('This test only works on a main thread');
}

const assert = require('assert');
const dc = require('diagnostics_channel');
const dgram = require('dgram');
const dns = require('dns');
const net = require('net');

// Network permission checks on an IP address publish the address and the port
// as the denied resource.

const resources = [];
dc.subscribe('node:permission-model:net', ({ resource }) => {
  resources.push(resource);
});

{
  const server = net.createServer();
  assert.throws(() => server.listen(0), {
    code: 'ERR_ACCESS_DENIED',
    permission: 'Net',
    resource: '[::]:0',
  });
}

{
  const client = net.connect({ port: 8080, host: '::1' });
  client.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_ACCESS_DENIED');
  }));
}

// The address is reported in its canonical form.
{
  const client = net.connect({ port: 8081, host: '0:0:0:0:0:0:0:1' });
  client.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_ACCESS_DENIED');
  }));
}

{
  const socket = dgram.createSocket('udp4');
  socket.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_ACCESS_DENIED');
  }));
  socket.bind(0, '127.0.0.1', common.mustNotCall());
}

{
  const socket = dgram.createSocket('udp6');
  socket.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_ACCESS_DENIED');
  }));
  socket.bind(0, '::1', common.mustNotCall());
}

dns.lookupService('127.0.0.1', 22, common.mustCall((err) => {
  assert.strictEqual(err.code, 'ERR_ACCESS_DENIED');
}));

process.on('exit', () => {
  assert.deepStrictEqual(resources.sort(), [
    '127.0.0.1:0',
    '127.0.0.1:22',
    '[::1]:0',
    '[::1]:8080',
    '[::1]:8081',
    '[::]:0',
  ].sort());
});

'use strict';
const common = require('../common');

// The receive BlockList must match IPv4 senders regardless of the
// default locale. Under the Turkish locale, 'IPv4'.toLocaleLowerCase()
// returns 'ıpv4' (dotless i), which is not a valid family name.

if (!common.hasFullICU)
  common.skip('missing full ICU');

const assert = require('assert');
const { spawnSync } = require('child_process');

if (process.argv[2] === 'child') {
  if ('I'.toLocaleLowerCase() !== '\u0131') {
    console.log('locale-not-applied');
    return;
  }

  const dgram = require('dgram');
  const net = require('net');

  const blockList = new net.BlockList();
  blockList.addAddress(common.localhostIPv4);

  const receiver = dgram.createSocket({
    type: 'udp4',
    receiveBlockList: blockList,
  });
  const sender = dgram.createSocket('udp4');

  receiver.on('message', common.mustNotCall());
  receiver.bind(0, common.localhostIPv4, common.mustCall(() => {
    const { port } = receiver.address();
    sender.send('hello', port, common.localhostIPv4, common.mustSucceed(() => {
      setTimeout(common.mustCall(() => {
        receiver.close();
        sender.close();
      }), common.platformTimeout(100));
    }));
  }));
  return;
}

const child = spawnSync(process.execPath, [__filename, 'child'], {
  env: { ...process.env, LANG: 'tr_TR.UTF-8', LC_ALL: 'tr_TR.UTF-8' },
  encoding: 'utf8',
});

assert.strictEqual(child.status, 0, child.stderr);
if (child.stdout.includes('locale-not-applied'))
  common.skip('Turkish locale not applied by ICU');

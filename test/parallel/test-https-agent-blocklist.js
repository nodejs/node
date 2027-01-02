'use strict';

const common = require('../common');
const assert = require('assert');

if (!common.hasCrypto)
  common.skip('missing crypto');

const https = require('https');
const net = require('net');
const fixtures = require('../common/fixtures');

const blockList = new net.BlockList();
blockList.addAddress('127.0.0.1');

const options = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
};

let connections = 0;
const server = https.createServer(options, (req, res) => {
  res.end('hello world\n');
});
server.on('connection', () => {
  connections++;
});

function check(err) {
  assert.strictEqual(err.code, 'ERR_IP_BLOCKED', err);
  // A blocked connection must never reach the server.
  assert.strictEqual(connections, 0);
}

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const port = server.address().port;

  // https.get() with the default (global) Agent and a per-request
  // blockList option.
  https.get({
    host: '127.0.0.1',
    port,
    blockList,
    rejectUnauthorized: false,
  }, common.mustNotCall())
    .on('error', common.mustCall((err) => {
      check(err);

      // https.get() with a custom https.Agent({ blockList }).
      const agent = new https.Agent({ blockList });
      https.get({
        host: '127.0.0.1',
        port,
        agent,
        rejectUnauthorized: false,
      }, common.mustNotCall())
        .on('error', common.mustCall((err) => {
          check(err);
          agent.destroy();
          server.close();
        }));
    }));
}));

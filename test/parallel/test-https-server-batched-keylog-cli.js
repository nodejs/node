'use strict';
const common = require('../common');
if (!common.hasCrypto) common.skip('missing crypto');
const fixtures = require('../common/fixtures');

// Batched HTTPS servers write their key log to the --tls-keylog file.

const assert = require('assert');
const fs = require('fs');
const { fork } = require('child_process');

if (process.argv[2] === 'test')
  return test();

const tmpdir = require('../common/tmpdir');
tmpdir.refresh();
const file = tmpdir.resolve('keylog.log');

const child = fork(__filename, ['test'], {
  execArgv: ['--tls-keylog=' + file],
});

child.on('close', common.mustCall((code, signal) => {
  assert.strictEqual(code, 0);
  assert.strictEqual(signal, null);
  const log = fs.readFileSync(file, 'utf8').trim().split('\n');
  // The client and the server log the same secret.
  assert.strictEqual(log.length, 2);
  assert.match(log[0], /^CLIENT_RANDOM /);
  assert.strictEqual(log[0], log[1]);
}));

function test() {
  const https = require('https');
  process.on('warning', common.mustCall((warning) => {
    assert.ok(warning.name === 'ExperimentalWarning' ||
              warning.message.startsWith('Using --tls-keylog'), warning);
  }, 2));
  const server = https.createServer({
    batched: true,
    key: fixtures.readKey('agent1-key.pem'),
    cert: fixtures.readKey('agent1-cert.pem'),
    // The number of key log lines depends on the protocol version.
    maxVersion: 'TLSv1.2',
  }, common.mustCall((req, res) => res.end('ok')));
  server.listen(0, '127.0.0.1', common.mustCall(() => {
    https.get({
      port: server.address().port,
      host: '127.0.0.1',
      agent: false,
      rejectUnauthorized: false,
    }, common.mustCall((res) => {
      res.resume();
      res.on('end', common.mustCall(() => server.close()));
    }));
  }));
}

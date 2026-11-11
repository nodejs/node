'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const fixtures = require('../common/fixtures');
const http = require('http');
const https = require('https');
const { once } = require('events');

const key = fixtures.readKey('agent1-key.pem');
const cert = fixtures.readKey('agent1-cert.pem');
const ca = fixtures.readKey('ca1-cert.pem');
const expectedError = /rejected by callback/;

function request(options) {
  return new Promise((resolve, reject) => {
    const req = http.request({
      protocol: 'https:',
      host: '127.0.0.1',
      servername: 'agent1',
      ca: [ca],
      ...options,
    }, (res) => {
      const socket = res.socket;
      res.resume();
      res.on('end', () => resolve({
        socket,
        reusedSocket: req.reusedSocket,
      }));
    });

    req.on('error', reject);
    req.end();
  });
}

async function run(version) {
  const server = https.createServer({
    key,
    cert,
    minVersion: version,
    maxVersion: version,
  }, (req, res) => {
    res.end('ok');
  });

  server.listen(0);
  await once(server, 'listening');

  const port = server.address().port;
  let acceptCalls = 0;
  let rejectCalls = 0;
  const acceptingCheck = () => {
    acceptCalls++;
  };
  const rejectingCheck = () => {
    rejectCalls++;
    return new Error('rejected by callback');
  };

  const sessionAgent = new https.Agent();
  const keepAliveAgent = new https.Agent({
    keepAlive: true,
    maxCachedSessions: 0,
  });
  const agentLevelAgent = new https.Agent({
    checkServerIdentity: acceptingCheck,
  });
  const unpinnedSessionAgent = new https.Agent();
  const unpinnedKeepAliveAgent = new https.Agent({
    keepAlive: true,
    maxCachedSessions: 0,
  });

  try {
    await request({
      port,
      agent: unpinnedSessionAgent,
    });
    await request({
      port,
      agent: unpinnedKeepAliveAgent,
    });
    const unpinnedResults = await Promise.allSettled([
      request({
        port,
        agent: unpinnedSessionAgent,
        checkServerIdentity: rejectingCheck,
      }),
      request({
        port,
        agent: unpinnedKeepAliveAgent,
        checkServerIdentity: rejectingCheck,
      }),
    ]);
    assert.deepStrictEqual(
      unpinnedResults.map(({ status }) => status),
      ['rejected', 'rejected']);
    for (const { reason } of unpinnedResults) {
      assert.match(reason.message, expectedError);
    }

    await request({
      port,
      agent: sessionAgent,
      checkServerIdentity: acceptingCheck,
    });
    assert.deepStrictEqual(sessionAgent._sessionCache.map, {});
    await assert.rejects(request({
      port,
      agent: sessionAgent,
      checkServerIdentity: rejectingCheck,
    }), expectedError);

    await request({
      port,
      agent: keepAliveAgent,
      checkServerIdentity: acceptingCheck,
    });
    await assert.rejects(request({
      port,
      agent: keepAliveAgent,
      checkServerIdentity: rejectingCheck,
    }), expectedError);

    const first = await request({
      port,
      agent: agentLevelAgent,
    });
    assert.strictEqual(first.socket.isSessionReused(), false);
    const second = await request({
      port,
      agent: agentLevelAgent,
    });
    assert.strictEqual(second.socket.isSessionReused(), true);

    assert.strictEqual(acceptCalls, 3);
    assert.strictEqual(rejectCalls, 4);
  } finally {
    sessionAgent.destroy();
    keepAliveAgent.destroy();
    agentLevelAgent.destroy();
    unpinnedSessionAgent.destroy();
    unpinnedKeepAliveAgent.destroy();
    server.close();
    await once(server, 'close');
  }
}

(async function() {
  await run('TLSv1.2');
  await run('TLSv1.3');
})().then(common.mustCall());

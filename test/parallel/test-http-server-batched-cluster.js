'use strict';
const common = require('../common');
if (common.isWindows) common.skip('cluster connections are not adopted on Windows');

// Batched servers in cluster workers share the primary's port or path, with
// both scheduling policies.

const assert = require('assert');
const cluster = require('cluster');
const http = require('http');
const net = require('net');
const { spawnSync } = require('child_process');
const tmpdir = require('../common/tmpdir');

const mode = process.argv[2];

function get(options) {
  return new Promise((resolve, reject) => {
    http.get({ ...options, agent: false }, (res) => {
      let body = '';
      res.setEncoding('latin1');
      res.on('data', (chunk) => { body += chunk; });
      res.on('end', () => resolve(body));
    }).on('error', reject);
  });
}

if (mode === 'tcp' || mode === 'pipe') {
  if (cluster.isPrimary) {
    let env;
    if (mode === 'pipe') {
      tmpdir.refresh();
      env = { BATCHED_PIPE: common.PIPE };
    }
    const addresses = new Set();
    let listening = 0;
    for (let i = 0; i < 2; i++) cluster.fork(env);
    cluster.on('listening', common.mustCall(async (worker, address) => {
      addresses.add(mode === 'pipe' ? address.address : address.port);
      if (++listening < 2) return;
      assert.strictEqual(addresses.size, 1);
      // The absolute path may be too long to connect to.
      const target = mode === 'pipe' ?
        { socketPath: common.PIPE } :
        { host: '127.0.0.1', port: address.port };
      const workers = Object.values(cluster.workers)
        .map((worker) => String(worker.process.pid));
      const pids = new Set();
      for (let i = 0; i < 20; i++) pids.add(await get(target));
      if (cluster.schedulingPolicy === cluster.SCHED_RR) {
        assert.deepStrictEqual([...pids].sort(), workers.sort());
      } else {
        // The kernel picks the worker that accepts a connection.
        for (const pid of pids) assert.ok(workers.includes(pid));
      }
      // The workers close their servers and exit.
      cluster.disconnect(common.mustCall());
    }, 2));
  } else {
    const server = http.createServer({ batched: true }, (req, res) => {
      res.end(String(process.pid));
    });
    server.on('close', common.mustCall());
    if (mode === 'pipe') {
      server.listen(process.env.BATCHED_PIPE, common.mustCall(() => {
        assert.strictEqual(server.address(), process.env.BATCHED_PIPE);
      }));
    } else {
      server.listen(0, '127.0.0.1');
    }
  }
  return;
}

if (mode === 'in-use') {
  if (cluster.isPrimary) {
    const blocker = net.createServer();
    blocker.listen(0, '127.0.0.1', common.mustCall(() => {
      const worker = cluster.fork({ BATCHED_PORT: blocker.address().port });
      worker.on('message', common.mustCall((code) => {
        assert.strictEqual(code, 'EADDRINUSE');
        blocker.close();
        worker.disconnect();
      }));
    }));
  } else {
    const server = http.createServer({ batched: true }, common.mustNotCall());
    server.on('listening', common.mustNotCall());
    server.on('error', common.mustCall((err) => process.send(err.code)));
    server.listen(+process.env.BATCHED_PORT, '127.0.0.1');
  }
  return;
}

for (const policy of ['rr', 'none']) {
  for (const scenario of ['tcp', 'pipe', 'in-use']) {
    const child = spawnSync(process.execPath,
                            ['--no-warnings', __filename, scenario], {
                              env: { ...process.env,
                                     NODE_CLUSTER_SCHED_POLICY: policy },
                              encoding: 'utf8',
                            });
    assert.strictEqual(child.status, 0,
                       `${policy} ${scenario}: ${child.stderr}`);
  }
}

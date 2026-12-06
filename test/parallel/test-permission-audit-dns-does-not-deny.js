'use strict';

const common = require('../common');
const { isMainThread } = require('worker_threads');

if (!isMainThread) {
  common.skip('This test only works on a main thread');
}

const assert = require('assert');
const dgram = require('dgram');
const { spawn } = require('child_process');
const dnstools = require('../common/dns');

// In audit mode, dns.resolve*(), Resolver, dns.reverse() and
// dns.lookupService() must publish the denial on node:permission-model:net
// and carry on with the query instead of failing with ERR_ACCESS_DENIED.

const server = dgram.createSocket('udp4');

server.on('message', (msg, { address, port }) => {
  const parsed = dnstools.parseDNSPacket(msg);
  const { domain, type } = parsed.questions[0];
  const answer = type === 'PTR' ?
    { type: 'PTR', domain, ttl: 123, value: 'example.org' } :
    { type: 'A', domain, ttl: 123, address: '1.2.3.4' };
  server.send(dnstools.writeDNSPacket({
    id: parsed.id,
    questions: parsed.questions,
    answers: [answer],
  }), port, address);
});

const childScript = `
  const dc = require('node:diagnostics_channel');
  const dns = require('node:dns');
  const msgs = [];
  dc.subscribe('node:permission-model:net', (m) => msgs.push({
    permission: m.permission,
    resource: m.resource,
  }));
  const results = {};
  const resolver = new dns.promises.Resolver();
  resolver.setServers([process.env.DNS_SERVER]);
  dns.setServers([process.env.DNS_SERVER]);

  const code = (e) => (e ? e.code : null);
  const run = async () => {
    await new Promise((resolve) => {
      dns.resolve4('example.org', (e, a) => {
        results.resolve4 = { code: code(e), value: a };
        resolve();
      });
    });
    try {
      results.resolverResolve4 = {
        code: null,
        value: await resolver.resolve4('example.org'),
      };
    } catch (e) {
      results.resolverResolve4 = { code: code(e) };
    }
    await new Promise((resolve) => {
      dns.reverse('127.0.0.1', (e, a) => {
        results.reverse = { code: code(e), value: a };
        resolve();
      });
    });
    await new Promise((resolve) => {
      dns.lookupService('127.0.0.1', 22, (e) => {
        results.lookupService = { code: code(e) };
        resolve();
      });
    });
    console.log('RESULT ' + JSON.stringify(results));
    console.log('AUDIT ' + JSON.stringify(msgs));
  };
  run();
`;

server.bind(0, '127.0.0.1', common.mustCall(() => {
  const { port } = server.address();
  const env = { ...process.env, DNS_SERVER: `127.0.0.1:${port}` };
  const child = spawn(
    process.execPath,
    ['--permission-audit', '-e', childScript],
    { env });
  let stdout = '';
  let stderr = '';
  child.stdout.setEncoding('utf8').on('data', (d) => stdout += d);
  child.stderr.setEncoding('utf8').on('data', (d) => stderr += d);
  child.on('close', common.mustCall((status) => {
    server.close();
    assert.strictEqual(status, 0, stderr);
    const lines = stdout.split('\n');
    const resultLine = lines.find((l) => l.startsWith('RESULT '));
    const auditLine = lines.find((l) => l.startsWith('AUDIT '));
    assert.ok(resultLine, stdout);
    assert.ok(auditLine, stdout);
    const results = JSON.parse(resultLine.slice('RESULT '.length));
    const msgs = JSON.parse(auditLine.slice('AUDIT '.length));

    assert.deepStrictEqual(results.resolve4,
                           { code: null, value: ['1.2.3.4'] });
    assert.deepStrictEqual(results.resolverResolve4,
                           { code: null, value: ['1.2.3.4'] });
    assert.deepStrictEqual(results.reverse,
                           { code: null, value: ['example.org'] });
    // The system resolver answers lookupService(), whatever the outcome is.
    assert.notStrictEqual(results.lookupService.code, 'ERR_ACCESS_DENIED');

    for (const resource of ['example.org', '127.0.0.1']) {
      assert.ok(
        msgs.some((m) => m.permission === 'Net' && m.resource === resource),
        `no Net message for ${resource}: ${JSON.stringify(msgs)}`);
    }
  }));
}));

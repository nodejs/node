// Flags: --experimental-dtls --no-warnings

// Refs: https://github.com/nodejs/node/pull/68553
//
// Known issue: a DTLS 1.3 client loses a session ticket that arrives before
// both the server's ACK of the client's Finished and an earlier ticket.
// OpenSSL discards the ticket when the ACK completes the handshake, but then
// acknowledges it, so the server never sends it again, and the client cannot
// process any later handshake message, such as a KeyUpdate.
//
// A Node.js server does not send its second ticket before the first has been
// acknowledged, to avoid this (DTLSSession::SendSecondTicket()), so the
// server here is OpenSSL's s_server. When this test starts to pass, that
// workaround can be removed.

import {
  hasCrypto, mustCall, mustCallAtLeast, platformTimeout,
} from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import { spawn } from 'node:child_process';
import dgram from 'node:dgram';
import { once } from 'node:events';

// A known issue test is expected to fail, so where it cannot run it has to
// fail too. Change these to skip() when this is no longer a known issue test.
if (!hasCrypto) {
  assert.fail('skipping: missing crypto');
}

if (!process.features.dtls) {
  assert.fail('skipping: DTLS is not enabled');
}

if (process.config.variables.node_shared_openssl) {
  assert.fail('skipping: the openssl command may not match the shared library');
}

const { default: { opensslCli } } = await import('../common/crypto.js');

if (!opensslCli) {
  assert.fail('skipping: missing openssl-cli');
}

const { connect } = await import('node:dtls');

const HOST = '127.0.0.1';

// The MTU keeps each ticket in one datagram.
const server = spawn(opensslCli, [
  's_server', '-dtls1_3', '-accept', `${HOST}:0`,
  '-num_tickets', '2', '-mtu', '1400',
  '-cert', fixtures.path('keys/agent1-cert.pem'),
  '-key', fixtures.path('keys/agent1-key.pem'),
], { stdio: ['pipe', 'pipe', 'ignore'] });
process.on('exit', () => server.kill());

let output = '';
let port;
for await (const chunk of server.stdout.iterator({ destroyOnReturn: false })) {
  output += chunk;
  port = /ACCEPT .*:(\d+)\s/.exec(output)?.[1];
  if (port !== undefined) break;
}
server.stdout.resume();
if (port === undefined) {
  assert.fail('skipping: s_server did not start');
}

// The server's first datagrams in epoch 3, whose low bits are in the first
// byte of the unified header, are the ACK and the two tickets. The relay
// holds them until it has all three, and then sends the second ticket first.
const front = dgram.createSocket('udp4');
const back = dgram.createSocket('udp4');
let clientPort;
let held = [];
front.on('message', (msg, rinfo) => {
  clientPort = rinfo.port;
  back.send(msg, port, HOST);
});
back.on('message', (msg) => {
  if (held === undefined || (msg[0] & 0xe3) !== 0x23) {
    front.send(msg, clientPort, HOST);
    return;
  }
  held.push(msg);
  if (held.length === 3) {
    const [ack, first, second] = held;
    held = undefined;
    for (const out of [second, ack, first]) front.send(out, clientPort, HOST);
  }
});
front.bind(0, HOST);
back.bind(0, HOST);
await Promise.all([once(front, 'listening'), once(back, 'listening')]);

const client = connect(HOST, front.address().port, {
  rejectUnauthorized: false, minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3',
});
client.onerror = mustCall(0);
let tickets = 0;
const both = Promise.withResolvers();
client.onsessionticket = () => {
  if (++tickets === 2) both.resolve();
};
await client.opened;

// The server would send an unacknowledged ticket again after a second.
const timer = setTimeout(mustCallAtLeast(() => {
  assert.strictEqual(tickets, 2);
}, 0), platformTimeout(5000));
await both.promise;
clearTimeout(timer);
process.exit(0);

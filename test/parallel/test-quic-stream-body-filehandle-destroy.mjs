// Flags: --experimental-quic --no-warnings

// Destroying a stream whose body is a FileHandle while a read from the file
// is still in flight must not touch the released outbound state when that
// read completes.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';
import { writeFileSync } from 'node:fs';
import { open } from 'node:fs/promises';
import { setImmediate as tick } from 'node:timers/promises';

const tmpdir = await import('../common/tmpdir.js');

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');

tmpdir.refresh();
const testFile = tmpdir.resolve('quic-fh-destroy.bin');
writeFileSync(testFile, Buffer.alloc(1024 * 1024, 0x61));

const serverEndpoint = await listen(mustCall((serverSession) => {
  serverSession.onstream = (stream) => stream.destroy();
}));

const clientSession = await connect(serverEndpoint.address);
await clientSession.opened;

const kIterations = 20;
for (let i = 0; i < kIterations; i++) {
  const fh = await open(testFile, 'r');
  const stream = clientSession.createBidirectionalStream({ body: fh });
  // Opening the stream starts the first (asynchronous) read of the file.
  stream.destroy();
  assert.strictEqual(stream.destroyed, true);
}

// Let the pending reads complete.
for (let i = 0; i < 10; i++) await tick();

// The session is still usable afterwards.
const fh = await open(testFile, 'r');
const stream = clientSession.createBidirectionalStream({ body: fh });
stream.destroy();

clientSession.destroy();
await serverEndpoint.close();

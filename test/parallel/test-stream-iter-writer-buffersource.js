// Flags: --experimental-stream-iter
'use strict';

// Writers accept any BufferSource as bytes: an ArrayBuffer, a
// SharedArrayBuffer, or any ArrayBufferView. Shared and resizable memory is
// copied when it is written. Other values are converted to strings.

const common = require('../common');
const assert = require('assert');
const { open } = require('fs/promises');
const { readFileSync } = require('fs');
const { Writable } = require('stream');
const tmpdir = require('../common/tmpdir');
const {
  broadcast,
  bytes,
  fromWritable,
  push,
} = require('stream/iter');

// Each returns a chunk whose bytes are 1, 2, 3, 4.
function bufferSources() {
  const bytes = [1, 2, 3, 4];
  const ab = Uint8Array.from(bytes).buffer;
  const sab = new SharedArrayBuffer(4);
  new Uint8Array(sab).set(bytes);
  const rab = new ArrayBuffer(4, { maxByteLength: 8 });
  new Uint8Array(rab).set(bytes);
  const offset = new ArrayBuffer(6);
  new Uint8Array(offset).set(bytes, 1);
  return [
    ['ArrayBuffer', ab],
    ['SharedArrayBuffer', sab],
    ['resizable ArrayBuffer', rab],
    ['DataView', new DataView(offset, 1, 4)],
    ['Uint16Array', new Uint16Array(Uint8Array.from(bytes).buffer)],
    ['Int8Array', Int8Array.from(bytes)],
    ['Float32Array', new Float32Array(Uint8Array.from(bytes).buffer)],
    ['Buffer', Buffer.from(bytes)],
    ['Uint16Array over SharedArrayBuffer', new Uint16Array(sab)],
    ['DataView over SharedArrayBuffer', new DataView(sab)],
    ['length-tracking Uint16Array', new Uint16Array(rab)],
  ];
}

const kExpected = Uint8Array.of(1, 2, 3, 4);

function writers() {
  return [
    ['push', () => {
      const { writer, readable } = push();
      const result = bytes(readable);
      return { writer, done: () => result };
    }],
    ['broadcast', () => {
      const { writer, broadcast: bc } = broadcast();
      const result = bytes(bc.push());
      return { writer, done: () => result };
    }],
    ['fromWritable', () => {
      const chunks = [];
      const writable = new Writable({
        write(chunk, encoding, callback) {
          chunks.push(chunk);
          callback();
        },
      });
      const writer = fromWritable(writable);
      return {
        writer,
        done: async () => new Uint8Array(Buffer.concat(chunks)),
      };
    }],
  ];
}

async function testWritersAcceptBufferSources() {
  for (const [writerName, createWriter] of writers()) {
    for (const method of ['write', 'writeSync', 'writev', 'writevSync']) {
      for (const [name, chunk] of bufferSources()) {
        const { writer, done } = createWriter();
        const vector = method.startsWith('writev');
        const accepted = await writer[method](vector ? [chunk] : chunk);
        // fromWritable() has no synchronous writes.
        if (accepted === false) {
          assert.strictEqual(writerName, 'fromWritable');
          await writer[method.slice(0, -4)](vector ? [chunk] : chunk);
        }
        await writer.end();
        assert.deepStrictEqual(await done(), kExpected,
                               `${writerName} ${method} ${name}`);
      }
    }
  }
}

// A mixed writev() batch.
async function testMixedBatch() {
  const { writer, readable } = push();
  const sab = new SharedArrayBuffer(1);
  new Uint8Array(sab)[0] = 0x63;
  writer.writevSync([
    'a', Uint8Array.of(0x62).buffer, new DataView(sab), new Uint16Array(0),
  ]);
  writer.endSync();
  assert.deepStrictEqual(await bytes(readable), Uint8Array.of(0x61, 0x62, 0x63));
}

// Fixed-length, non-shared buffers are written without a copy; shared and
// resizable ones are copied when they are written.
async function testCopyOnWrite() {
  {
    const ab = new ArrayBuffer(4);
    const { writer, readable } = push();
    writer.writeSync(ab);
    writer.writeSync(new DataView(ab, 1, 2));
    writer.endSync();
    const batches = [];
    for await (const batch of readable) batches.push(...batch);
    assert.strictEqual(batches[0].buffer, ab);
    assert.strictEqual(batches[1].buffer, ab);
    assert.strictEqual(batches[1].byteOffset, 1);
    assert.strictEqual(batches[1].byteLength, 2);
  }
  for (let i = 0; i < bufferSources().length; i++) {
    // Fresh sources each time: some of them share a buffer.
    const [name, chunk] = bufferSources()[i];
    const buffer = ArrayBuffer.isView(chunk) ? chunk.buffer : chunk;
    if (!(buffer instanceof SharedArrayBuffer) && !buffer.resizable) continue;
    const { writer, readable } = push();
    writer.writeSync(chunk);
    new Uint8Array(buffer).fill(9);
    if (buffer.resizable) buffer.resize(1);
    writer.endSync();
    const result = await bytes(readable);
    assert.deepStrictEqual(result, kExpected, name);
    assert.strictEqual(result.buffer.resizable, false);
    assert.ok(result.buffer instanceof ArrayBuffer);
  }
}

// Detached buffers are rejected with a TypeError.
async function testDetached() {
  const ab = new ArrayBuffer(4);
  const u16 = new Uint16Array(ab);
  ab.transfer();
  const kDetached = { name: 'TypeError', code: 'ERR_INVALID_STATE' };
  for (const chunk of [ab, u16]) {
    const { writer } = push();
    assert.throws(() => writer.writeSync(chunk), kDetached);
    assert.throws(() => writer.writevSync([chunk]), kDetached);
    await assert.rejects(writer.write(chunk), kDetached);
    await assert.rejects(writer.writev([chunk]), kDetached);
    assert.strictEqual(writer.endSync(), 0);
  }
}

// Other values keep the Web IDL union conversion to a string.
async function testOtherValuesConvertedToStrings() {
  const { writer, readable } = push();
  writer.writeSync(12);
  writer.writeSync({ toString() { return 'ab'; } });
  writer.writevSync([null, true]);
  writer.writeSync([1, 2]);
  writer.endSync();
  assert.strictEqual(new TextDecoder().decode(await bytes(readable)),
                     '12abnulltrue1,2');
}

async function testFileHandleWriter() {
  tmpdir.refresh();
  const file = tmpdir.resolve('writer-buffersource.bin');
  const fh = await open(file, 'w');
  const w = fh.writer();
  const chunks = bufferSources().map(([, chunk]) => chunk);
  for (let i = 0; i < chunks.length; i++) {
    if (i % 4 === 0) await w.write(chunks[i]);
    else if (i % 4 === 1) assert.strictEqual(w.writeSync(chunks[i]), true);
    else if (i % 4 === 2) await w.writev([chunks[i]]);
    else assert.strictEqual(w.writevSync([chunks[i]]), true);
  }
  await w.end();
  await fh.close();
  const expected = Buffer.alloc(chunks.length * 4);
  for (let i = 0; i < chunks.length; i++) expected.set(kExpected, i * 4);
  assert.deepStrictEqual(readFileSync(file), expected);
}

Promise.all([
  testWritersAcceptBufferSources(),
  testMixedBatch(),
  testCopyOnWrite(),
  testDetached(),
  testOtherValuesConvertedToStrings(),
  testFileHandleWriter(),
]).then(common.mustCall());

// Flags: --experimental-stream-iter
'use strict';

// Shared and resizable memory is copied when stream/iter receives it, so
// that what was received cannot change or be resized afterwards. Other
// buffers are received without a copy, and detached ones are rejected.

const common = require('../common');
const assert = require('assert');
const { open } = require('fs/promises');
const { readFileSync } = require('fs');
const tmpdir = require('../common/tmpdir');
const {
  broadcast,
  bytes,
  bytesSync,
  from,
  fromSync,
  pull,
  pullSync,
  push,
} = require('stream/iter');

const kDetached = {
  name: 'TypeError',
  code: 'ERR_INVALID_STATE',
  message: /detached/,
};

// Each factory returns [value, change]: `value` covers the bytes 1, 2, 3,
// and `change()` changes or resizes that memory.
function sharedAndResizable() {
  const cases = [];
  {
    const sab = new SharedArrayBuffer(3);
    new Uint8Array(sab).set([1, 2, 3]);
    cases.push(['SharedArrayBuffer', sab, () => {
      new Uint8Array(sab).fill(9);
    }]);
  }
  {
    const sab = new SharedArrayBuffer(4);
    new Uint8Array(sab).set([0, 1, 2, 3]);
    cases.push(['Uint8Array over SharedArrayBuffer',
                new Uint8Array(sab, 1), () => new Uint8Array(sab).fill(9)]);
  }
  {
    const sab = new SharedArrayBuffer(3, { maxByteLength: 8 });
    new Uint8Array(sab).set([1, 2, 3]);
    cases.push(['length-tracking view of growable SharedArrayBuffer',
                new Uint8Array(sab), () => {
                  sab.grow(8);
                  new Uint8Array(sab).fill(9);
                }]);
  }
  {
    const sab = new SharedArrayBuffer(3);
    new Uint8Array(sab).set([1, 2, 3]);
    cases.push(['DataView over SharedArrayBuffer', new DataView(sab), () => {
      new Uint8Array(sab).fill(9);
    }]);
  }
  {
    const rab = new ArrayBuffer(3, { maxByteLength: 8 });
    new Uint8Array(rab).set([1, 2, 3]);
    cases.push(['resizable ArrayBuffer', rab, () => {
      rab.resize(8);
      new Uint8Array(rab).fill(9);
    }]);
  }
  {
    const rab = new ArrayBuffer(3, { maxByteLength: 8 });
    new Uint8Array(rab).set([1, 2, 3]);
    cases.push(['length-tracking Uint8Array', new Uint8Array(rab), () => {
      rab.resize(1);
    }]);
  }
  {
    const rab = new ArrayBuffer(4, { maxByteLength: 8 });
    new Uint8Array(rab).set([1, 2, 3, 4]);
    cases.push(['fixed-length view of resizable ArrayBuffer',
                new Uint8Array(rab, 0, 3), () => {
                  new Uint8Array(rab).fill(9);
                  rab.resize(0);
                }]);
  }
  {
    const rab = new ArrayBuffer(3, { maxByteLength: 8 });
    new Uint8Array(rab).set([1, 2, 3]);
    cases.push(['DataView of resizable ArrayBuffer', new DataView(rab), () => {
      rab.resize(8);
      new Uint8Array(rab).fill(9);
    }]);
  }
  return cases;
}

const kExpected = Uint8Array.of(1, 2, 3);

function assertReceived(chunk) {
  assert.deepStrictEqual(chunk, kExpected);
  const buffer = chunk.buffer;
  assert.ok(buffer instanceof ArrayBuffer);
  assert.strictEqual(buffer.resizable, false);
}

// from() and fromSync() copy a top-level input when they are called.
async function testTopLevelInput() {
  for (const [name, value, change] of sharedAndResizable()) {
    const source = from(value);
    change();
    const batches = [];
    for await (const batch of source) batches.push(batch);
    assert.strictEqual(batches.length, 1, name);
    assert.strictEqual(batches[0].length, 1, name);
    assertReceived(batches[0][0]);
  }
  for (const [name, value, change] of sharedAndResizable()) {
    const source = fromSync(value);
    change();
    const batches = [...source];
    assert.strictEqual(batches.length, 1, name);
    assertReceived(batches[0][0]);
  }
}

// Values yielded by a source are copied when they are normalized.
async function testYieldedValues() {
  for (const asBatch of [false, true]) {
    for (const [, value, change] of sharedAndResizable()) {
      async function* source() {
        yield asBatch ? [value] : value;
        change();
      }
      const chunks = [];
      for await (const batch of from(source())) chunks.push(...batch);
      assert.strictEqual(chunks.length, 1);
      assertReceived(chunks[0]);
    }
    for (const [, value, change] of sharedAndResizable()) {
      function* source() {
        yield asBatch ? [value] : value;
        change();
      }
      const chunks = [];
      for (const batch of fromSync(source())) chunks.push(...batch);
      assert.strictEqual(chunks.length, 1);
      assertReceived(chunks[0]);
    }
  }

  // In a batch of several chunks, only the shared one is copied.
  const fixed = Uint8Array.of(4, 5);
  const sab = new SharedArrayBuffer(3);
  new Uint8Array(sab).set([1, 2, 3]);
  const [batch] = [...fromSync([[fixed, new Uint8Array(sab)]])];
  new Uint8Array(sab).fill(9);
  assert.strictEqual(batch[0], fixed);
  assertReceived(batch[1]);
}

// Transform output is copied when it is normalized, for stateless and
// stateful, sync and async transforms.
async function testTransformOutput() {
  const shapes = [
    (value) => value,
    (value) => [value],
    (value) => [Uint8Array.of(0), value],
  ];
  for (const shape of shapes) {
    for (const [, value, change] of sharedAndResizable()) {
      let changed = false;
      const result = await bytes(pull(from('x'), (chunks) => {
        if (chunks === null) {
          if (!changed) change();
          changed = true;
          return null;
        }
        return shape(value);
      }));
      assert.deepStrictEqual(result.subarray(-3), kExpected);
    }
    for (const [, value, change] of sharedAndResizable()) {
      const result = bytesSync(pullSync(fromSync('x'), (chunks) => {
        if (chunks === null) {
          change();
          return null;
        }
        return shape(value);
      }));
      assert.deepStrictEqual(result.subarray(-3), kExpected);
    }
  }
  // Two transforms: the output of the first is copied before the second
  // sees it.
  for (const [, value, change] of sharedAndResizable()) {
    const seen = [];
    await bytes(pull(from('x'),
                     (chunks) => (chunks === null ? null : value),
                     (chunks) => {
                       if (chunks !== null) {
                         change();
                         seen.push(...chunks);
                       }
                       return chunks;
                     }));
    assert.strictEqual(seen.length, 1);
    assertReceived(seen[0]);
  }
  for (const [, value, change] of sharedAndResizable()) {
    const stateful = {
      async* transform(source) {
        for await (const chunks of source) {
          if (chunks === null) continue;
          yield value;
          change();
        }
      },
    };
    const result = await bytes(pull(from('x'), stateful));
    assertReceived(result);
  }
  for (const [, value, change] of sharedAndResizable()) {
    const stateful = {
      * transform(source) {
        for (const chunks of source) {
          if (chunks === null) continue;
          yield [value];
          change();
        }
      },
    };
    const result = bytesSync(pullSync(fromSync('x'), stateful));
    assertReceived(result);
  }
}

// Chunks passed to a writer are copied when they are passed.
async function testWriters() {
  const writers = [
    () => {
      const { writer, readable } = push();
      return { writer, readable };
    },
    () => {
      const { writer, broadcast: bc } = broadcast();
      return { writer, readable: bc.push() };
    },
  ];
  for (const createWriter of writers) {
    for (const method of ['write', 'writeSync', 'writev', 'writevSync']) {
      for (const [, value, change] of sharedAndResizable()) {
        if (!(value instanceof Uint8Array)) continue;
        const { writer, readable } = createWriter();
        const result = writer[method](
          method.startsWith('writev') ? [value] : value);
        change();
        await result;
        writer.endSync();
        assertReceived(await bytes(readable));
      }
    }
  }
}

async function testFileHandleWriter() {
  tmpdir.refresh();
  const file = tmpdir.resolve('receive-bytes.bin');
  const fh = await open(file, 'w');
  const w = fh.writer();
  const sab = new SharedArrayBuffer(3);
  new Uint8Array(sab).set([1, 2, 3]);
  const pending = w.write(new Uint8Array(sab));
  new Uint8Array(sab).fill(9);
  await pending;
  const rab = new ArrayBuffer(2, { maxByteLength: 4 });
  new Uint8Array(rab).set([4, 5]);
  const pending2 = w.writev([new Uint8Array(rab)]);
  rab.resize(0);
  await pending2;
  await w.end();
  await fh.close();
  assert.deepStrictEqual(readFileSync(file), Buffer.from([1, 2, 3, 4, 5]));
}

// Fixed-length, non-shared buffers are not copied.
async function testFixedBuffersNotCopied() {
  const ab = new ArrayBuffer(4);
  const [[chunk]] = [...fromSync(ab)];
  assert.strictEqual(chunk.buffer, ab);
  const u8 = new Uint8Array(ab, 1, 2);
  assert.strictEqual([...fromSync(u8)][0][0], u8);
  const u16 = new Uint16Array(ab);
  const [[fromU16]] = [...fromSync(u16)];
  assert.strictEqual(fromU16.buffer, ab);
  const { writer, readable } = push();
  writer.writeSync(u8);
  writer.endSync();
  for await (const batch of readable) assert.strictEqual(batch[0], u8);
}

// Detached buffers are rejected with a TypeError.
async function testDetached() {
  const detached = () => {
    const ab = new ArrayBuffer(4);
    const view = new Uint8Array(ab);
    const u16 = new Uint16Array(ab);
    ab.transfer();
    return { ab, view, u16 };
  };
  for (const key of ['ab', 'view', 'u16']) {
    assert.throws(() => fromSync(detached()[key]), kDetached);
    assert.throws(() => from(detached()[key]), kDetached);
    const value = detached()[key];
    await assert.rejects(bytes(from((async function*() {
      yield value;
    })())), kDetached);
    assert.throws(() => bytesSync(fromSync([[detached()[key]]])), kDetached);
    await assert.rejects(
      bytes(pull(from('x'), (c) => (c === null ? null : [value]))),
      kDetached);
  }
  const { view } = detached();
  const { writer } = push();
  assert.throws(() => writer.writeSync(view), kDetached);
  assert.throws(() => writer.writevSync([view]), kDetached);
  await assert.rejects(writer.write(view), kDetached);
  await assert.rejects(writer.writev([view]), kDetached);
}

Promise.all([
  testTopLevelInput(),
  testYieldedValues(),
  testTransformOutput(),
  testWriters(),
  testFileHandleWriter(),
  testFixedBuffersNotCopied(),
  testDetached(),
]).then(common.mustCall());

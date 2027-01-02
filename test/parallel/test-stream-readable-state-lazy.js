'use strict';

const common = require('../common');
const assert = require('node:assert');
const { Readable, Writable } = require('node:stream');

const sink = (cb) => new Writable({ write(c, _, done) { cb?.(c); done(); } });
const hasAllocatedArray = (state) =>
  Object.getOwnPropertySymbols(state).some((s) => Array.isArray(state[s]));

// Lazy accessors, null-assignment safety, empty setEncoding, onEofChunk, and _fromList
{
  const r = new Readable({ read() {} });
  const state = r._readableState;

  assert.strictEqual(Object.hasOwn(state, 'buffer'), false);
  assert.strictEqual(Object.hasOwn(state, 'pipes'), false);
  assert.strictEqual(hasAllocatedArray(state), false);
  assert.strictEqual(state.pipesCount, 0);
  assert.strictEqual(r.unpipe(), r);
  assert.strictEqual(hasAllocatedArray(state), false);

  const buf = state.buffer;
  assert.deepStrictEqual(buf, []);
  assert.strictEqual(state.buffer, buf);
  assert.strictEqual(hasAllocatedArray(state), true);

  const pipes = state.pipes;
  assert.deepStrictEqual(pipes, []);
  assert.strictEqual(state.pipes, pipes);

  state.buffer = null;
  state.pipes = null;
  assert.strictEqual(state.buffer, null);
  assert.strictEqual(state.pipes, null);
  assert.strictEqual(state.pipesCount, 0);
  assert.strictEqual(r.unpipe(), r);
  assert.strictEqual(r.unpipe(sink()), r);

  const rEnc = new Readable({ read() {} });
  rEnc.setEncoding('utf8');
  assert.strictEqual(hasAllocatedArray(rEnc._readableState), false);
  rEnc.push(Buffer.from([0xC2]));
  assert.strictEqual(hasAllocatedArray(rEnc._readableState), false);
  rEnc.push(null);
  assert.strictEqual(rEnc.read(), '\uFFFD');
  assert.strictEqual(rEnc.read(), null);

  const mock = { buffer: [Buffer.from('ab'), Buffer.from('cd')], bufferIndex: 0, length: 4 };
  assert.strictEqual(Readable._fromList(3, mock).toString(), 'abc');
}

// pipe() -> unpipe() (with and without dest) -> re-pipe()
{
  const chunks = [];
  const r = new Readable({ read() {} });
  const w1 = sink((c) => chunks.push(`w1:${c}`));
  const w2 = sink((c) => chunks.push(`w2:${c}`));

  r.pipe(w1);
  assert.strictEqual(r._readableState.pipesCount, 1);
  r.unpipe(w1);
  assert.strictEqual(r._readableState.pipesCount, 0);

  r.pipe(w1);
  r.pipe(w2);
  assert.strictEqual(r._readableState.pipesCount, 2);
  r.unpipe();
  assert.strictEqual(r._readableState.pipesCount, 0);
  assert.strictEqual(hasAllocatedArray(r._readableState), false);

  r.pipe(w2);
  r.push('ok');
  r.push(null);
  w2.on('finish', common.mustCall(() => assert.deepStrictEqual(chunks, ['w2:ok'])));
}

// readableBuffer during flowSync (fastChunk != null)
{
  let observed = null;
  let count = 0;
  const r = new Readable({
    read() {
      this.push(count < 2 ? Buffer.from(`c${count++}`) : null);
    },
  });
  r.on('data', common.mustCall(() => {
    if (observed === null && r._readableState.fastChunk != null) {
      observed = r.readableBuffer.map((b) => b.toString());
    }
  }, 2));
  r.on('end', common.mustCall(() => assert.deepStrictEqual(observed, ['c1'])));
}

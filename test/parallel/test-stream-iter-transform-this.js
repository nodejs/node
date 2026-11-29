// Flags: --experimental-stream-iter
'use strict';

// Stateless transforms are called with `this` undefined, so they cannot
// reach (or alter) the internal list of transforms of the pipeline.
// Stateful transforms are called as methods of the transform object.

const common = require('../common');
const assert = require('assert');
const {
  from, fromSync, pull, pullSync, push, broadcast, share, shareSync,
  text, textSync,
} = require('stream/iter');

function strictTransform(chunks) {
  assert.strictEqual(this, undefined);
  return chunks;
}

// A sloppy-mode function called with `this` undefined sees globalThis.
// (The functions of this file are strict.)
const sloppyTransform = new Function('chunks', `
  if (this !== globalThis) throw new Error('unexpected this');
  return chunks;
`);

// A transform that tries to inject another transform through `this`.
function injectingTransform(chunks) {
  if (this != null && typeof this.push === 'function') {
    this.push(() => [new TextEncoder().encode('INJECTED')]);
  }
  return chunks;
}

async function testAsyncPull() {
  assert.strictEqual(
    await text(pull(from(['a', 'b']), strictTransform, strictTransform)),
    'ab');
  assert.strictEqual(
    await text(pull(from('a'), sloppyTransform, sloppyTransform)), 'a');
  assert.strictEqual(
    await text(pull(from(['a', 'b']), injectingTransform, strictTransform)),
    'ab');
  // Async results and flushes are called the same way.
  const asyncTransform = common.mustCallAtLeast(async function(chunks) {
    assert.strictEqual(this, undefined);
    return chunks;
  });
  assert.strictEqual(
    await text(pull(from('xy'), asyncTransform, strictTransform)), 'xy');
}

function testSyncPull() {
  assert.strictEqual(
    textSync(pullSync(fromSync(['a', 'b']), strictTransform, strictTransform)),
    'ab');
  assert.strictEqual(
    textSync(pullSync(fromSync('a'), sloppyTransform)), 'a');
  assert.strictEqual(
    textSync(pullSync(fromSync(['a', 'b']), injectingTransform,
                      strictTransform)),
    'ab');
}

async function testMultiConsumer() {
  {
    const { writer, readable } = push(injectingTransform, strictTransform);
    writer.writeSync('p');
    writer.endSync();
    assert.strictEqual(await text(readable), 'p');
  }
  {
    const { writer, broadcast: bc } = broadcast();
    const consumer = bc.push(injectingTransform, strictTransform);
    writer.writeSync('b');
    writer.endSync();
    assert.strictEqual(await text(consumer), 'b');
  }
  {
    const shared = share(from('s'));
    assert.strictEqual(
      await text(shared.pull(injectingTransform, strictTransform)), 's');
  }
  {
    const shared = shareSync(fromSync('t'));
    assert.strictEqual(
      textSync(shared.pull(injectingTransform, strictTransform)), 't');
  }
}

async function testStatefulReceiver() {
  const asyncTransform = {
    transform: common.mustCall(async function*(source) {
      assert.strictEqual(this, asyncTransform);
      yield* source;
    }),
  };
  assert.strictEqual(await text(pull(from('a'), asyncTransform)), 'a');

  const syncTransform = {
    transform: common.mustCall(function*(source) {
      assert.strictEqual(this, syncTransform);
      yield* source;
    }),
  };
  assert.strictEqual(textSync(pullSync(fromSync('a'), syncTransform)), 'a');
}

testSyncPull();
Promise.all([
  testAsyncPull(),
  testMultiConsumer(),
  testStatefulReceiver(),
]).then(common.mustCall());

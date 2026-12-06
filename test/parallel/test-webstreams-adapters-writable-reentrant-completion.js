'use strict';

require('../common');
const assert = require('node:assert/strict');
const { createHook } = require('node:async_hooks');
const { Writable } = require('node:stream');
const { test } = require('node:test');

const kPending = Symbol('pending');
const getNeedDrain =
  Object.getOwnPropertyDescriptor(Writable.prototype, 'writableNeedDrain').get;

async function checkReentrantWrite(source, abort) {
  let nativeCallback;
  const writable = new Writable({
    highWaterMark: 1,
    write(chunk, encoding, callback) {
      nativeCallback = callback;
    },
  });
  const writer = Writable.toWeb(writable).getWriter();
  const reason = new Error('reentrant abort');
  const closed = writer.closed.catch((error) => error);
  await writer.ready;

  let triggered = false;
  let aborted;
  let abortResult = kPending;
  function finishNativeWrite() {
    const callback = nativeCallback;
    nativeCallback = undefined;
    callback?.();
  }

  function reenter() {
    if (triggered || nativeCallback === undefined) return;
    triggered = true;
    if (abort) {
      aborted = writer.abort(reason).then(
        () => { abortResult = undefined; },
        (error) => { abortResult = error; },
      );
    } else {
      finishNativeWrite();
    }
  }

  let hook;
  if (source === 'writableNeedDrain') {
    Object.defineProperty(writable, 'writableNeedDrain', {
      get() {
        const needDrain = getNeedDrain.call(this);
        reenter();
        return needDrain;
      },
    });
  } else {
    // The native write supplies the callback before the adapter creates the
    // promise it will wait on. Reenter on that first promise creation.
    hook = createHook({
      init(id, type) {
        if (type === 'PROMISE') reenter();
      },
    }).enable();
  }

  let pending;
  try {
    pending = writer.write(Buffer.from('x'));
  } finally {
    hook?.disable();
  }
  let writeResult = kPending;
  pending.then(() => {
    writeResult = undefined;
  }).catch((error) => {
    writeResult = error;
  });

  try {
    await new Promise(setImmediate);
    assert.strictEqual(triggered, true);
    assert.strictEqual(writeResult, abort ? reason : undefined);
    if (abort) {
      assert.strictEqual(abortResult, undefined);
      assert.strictEqual(writable.destroyed, true);
    }
  } finally {
    finishNativeWrite();
    if (aborted !== undefined) {
      await aborted;
    } else if (writeResult === kPending) {
      await writer.abort(reason);
    } else if (writeResult === undefined) {
      await writer.close();
    }
  }
  assert.strictEqual(await closed, abort ? reason : undefined);
}

for (const source of ['writableNeedDrain', 'promise init']) {
  test(`Web write completes when the native callback runs during ${source}`,
       () => checkReentrantWrite(source, false));
  test(`Web write rejects when aborted during ${source}`,
       () => checkReentrantWrite(source, true));
}

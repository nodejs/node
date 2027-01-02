'use strict';

// Verify that lazily initializing TTY stdio streams (and their SIGWINCH
// listeners) inside AsyncLocalStorage.run() does not retain the active
// request store, while preserving caller context for write callbacks.
// Refs: https://github.com/nodejs/node/issues/48651

require('../common');
const assert = require('node:assert');
const { spawnSync } = require('node:child_process');

// Run each scenario in a fresh child process without loading test/common or
// node:assert before the first stdio access (node:assert loads
// internal/util/colors, which eagerly touches process.stderr).
const childScript = `
'use strict';
const { AsyncLocalStorage } = require('node:async_hooks');
const { setImmediate: setImmediatePromise } = require('node:timers/promises');

const caseName = process.argv[1];

function fail(msg) {
  throw new Error(caseName + ': ' + msg);
}

async function gcUntil(predicate) {
  for (let i = 0; i < 20; i++) {
    await setImmediatePromise();
    global.gc();
    if (predicate()) return;
  }
  fail('AsyncLocalStorage store was not garbage collected');
}

function runSingleAccess(als) {
  const obj = {};
  const store = { obj };
  const storeRef = new WeakRef(store);
  const objRef = new WeakRef(obj);

  als.run(store, () => {
    switch (caseName) {
      case 'touch-stdout':
        if (process.stdout.isTTY !== true) fail('stdout is not TTY');
        if (process.listenerCount('SIGWINCH') === 0) fail('missing SIGWINCH');
        break;
      case 'touch-stderr':
        if (process.stderr.isTTY !== true) fail('stderr is not TTY');
        if (process.listenerCount('SIGWINCH') === 0) fail('missing SIGWINCH');
        break;
      case 'touch-stdin':
        if (process.stdin.isTTY !== true) fail('stdin is not TTY');
        break;
      case 'warm-string-then-object':
        console.log(als.getStore().obj);
        break;
      default:
        fail('unknown case');
    }
    if (als.getStore() !== storeRef.deref()) fail('store not preserved');
  });

  return { storeRef, objRef };
}

function writeWithContext(als, streamName, id) {
  const store = { id };
  const storeRef = new WeakRef(store);

  const done = new Promise((resolve, reject) => {
    als.run(store, () => {
      if (process[streamName].isTTY !== true) {
        return reject(new Error(streamName + ' is not TTY'));
      }
      process[streamName].write(streamName + '-' + id + '\\n', (err) => {
        if (err) return reject(err);
        if (als.getStore()?.id !== id) {
          return reject(new Error(streamName + ' callback ALS mismatch for ' + id));
        }
        resolve();
      });
      if (als.getStore() !== storeRef.deref()) {
        reject(new Error(streamName + ' sync ALS mismatch'));
      }
    });
  });

  return { storeRef, done };
}

(async () => {
  const als = new AsyncLocalStorage();

  if (caseName === 'warm-string-then-object') {
    console.log('outer');
    await setImmediatePromise();
  }

  if (caseName === 'write-callbacks') {
    const refs = [];
    for (let i = 0; i < 2; i++) {
      const out = writeWithContext(als, 'stdout', i);
      refs.push(out.storeRef);
      await out.done;

      const err = writeWithContext(als, 'stderr', i);
      refs.push(err.storeRef);
      await err.done;
    }
    await gcUntil(() => refs.every((r) => r.deref() === undefined));
    return;
  }

  const { storeRef, objRef } = runSingleAccess(als);
  // The coverage inspector retains console arguments independently of ALS.
  if (process.env.NODE_V8_COVERAGE && process.features.inspector) {
    require('node:inspector').console.clear();
  }
  await setImmediatePromise();
  await gcUntil(
    () => storeRef.deref() === undefined && objRef.deref() === undefined,
  );
})().catch((err) => {
  process._rawDebug(err.stack || String(err));
  process.exitCode = 1;
});
`;

const cases = [
  'touch-stdout',
  'touch-stderr',
  'touch-stdin',
  'warm-string-then-object',
  'write-callbacks',
];

for (const caseName of cases) {
  const res = spawnSync(
    process.execPath,
    ['--expose-gc', '-e', childScript, '--', caseName],
    { stdio: 'inherit' },
  );
  assert.strictEqual(res.status, 0);
  assert.strictEqual(res.signal, null);
}
